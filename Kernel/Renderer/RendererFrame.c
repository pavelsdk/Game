/*
        RendererFrame.c - the frame API (BeginFrame / DrawMesh / EndFrame) and
        the per-frame command recording: G-buffer pass, cluster light binning,
        clustered deferred lighting and the tone-mapped composition.
*/

#include "RendererInternal.h"

// Helpers

static F64 RendererFrame_Clock()
{
        LARGE_INTEGER Counter;
        QueryPerformanceCounter(&Counter);
        return (F64)Counter.QuadPart;
}

static F64 RendererFrame_ClockFrequency()
{
        LARGE_INTEGER Frequency;
        QueryPerformanceFrequency(&Frequency);
        return (F64)Frequency.QuadPart;
}

static F32 RendererFrame_ClockMs(F64 Start)
{
        return (F32)((RendererFrame_Clock() - Start) * 1000.0 / RendererFrame_ClockFrequency());
}

// Keep the fence invariant after a fence reset without a real submit: an
// empty command buffer (the module upload scratch) signals the fence so the
// next BeginFrame does not wait forever. ConsumeAcquire also retires a
// pending acquire semaphore (record / submit failures); after a failed
// acquire it is unsignaled and must not be waited on.
static void RendererFrame_SignalFence(RendererFrame* Frame, Bool ConsumeAcquire)
{
        VkCommandBufferBeginInfo BeginInfo;
        VkSubmitInfo SubmitInfo;
        VkPipelineStageFlags WaitStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;

        // the scratch command buffer is the upload command buffer: a pending
        // upload batch must be retired before it is recorded into again
        RendererMemory_WaitPendingUpload();
        memset(&BeginInfo, 0, sizeof(BeginInfo));
        BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        Vk.BeginCommandBuffer(GlobalRenderer.UploadCommand, &BeginInfo);
        Vk.EndCommandBuffer(GlobalRenderer.UploadCommand);
        memset(&SubmitInfo, 0, sizeof(SubmitInfo));
        SubmitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        if (ConsumeAcquire)
        {
                SubmitInfo.waitSemaphoreCount = 1;
                SubmitInfo.pWaitSemaphores = &Frame->AcquireSemaphore;
                SubmitInfo.pWaitDstStageMask = &WaitStage;
        }
        SubmitInfo.commandBufferCount = 1;
        SubmitInfo.pCommandBuffers = &GlobalRenderer.UploadCommand;
        Vk.QueueSubmit(GlobalRenderer.Queue, 1, &SubmitInfo, Frame->Fence);
        Vk.DeviceWaitIdle(GlobalRenderer.Device);
}

// Exponential smoothing for the frame time stats: the first sample seeds it.

static F32 RendererFrame_Smooth(F32 Current, F32 Value)
{
        return Current <= 0.0f ? Value : Current * 0.9f + Value * 0.1f;
}

// A lost device can leave a fence unsignaled forever, so the wait is bounded:
// on a timeout the device idle call surfaces VK_ERROR_DEVICE_LOST (and the
// frame fails) instead of hanging the process.

static Bool RendererFrame_WaitForFrameSlot(RendererFrame* Frame)
{
        U32 Attempt;

        for (Attempt = 0; Attempt < 2; ++Attempt)
        {
                VkResult Result = Vk.WaitForFences(GlobalRenderer.Device, 1, &Frame->Fence, VK_TRUE, (U64)5 * 1000 * 1000 * 1000);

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

// GPU pass times of the frame that just finished on this slot, into the stats.

static void RendererFrame_ReadTimestamps(RendererOutput* Output)
{
        U64 Ticks[RENDERER_TIMESTAMP_QUERIES];
        U64 Diff[4];
        U32 First = Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES;
        F32 Scale;
        U32 I;

        if (Output->TimestampPool == VK_NULL_HANDLE)
        {
                return;
        }
        // The frame fences start out signaled, so the first use of a slot
        // passes the fence wait before any of its command buffers has
        // executed and its queries are still uninitialized (a host-side
        // vkResetQueryPool would need the hostQueryReset feature). Instead
        // the slot is only read after its command buffer - which resets and
        // writes its queries - has completed a submission.
        if (!Output->Frames[Output->FrameIndex].TimestampsWritten)
        {
                return; // keep the previous stats
        }
        if (Vk.GetQueryPoolResults(GlobalRenderer.Device, Output->TimestampPool, First, RENDERER_TIMESTAMP_QUERIES,
                sizeof(Ticks), Ticks, sizeof(U64), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        {
                return; // never written or not ready yet: keep the previous values
        }
        // Pass times as pairs inside one command buffer each: 0-1 G-buffer,
        // 1-2 binning, 2-3 lighting and 4-5 composition (4 fires only after
        // the acquire wait of the composition batch). The gap between the two
        // batches - the swapchain acquire stall under vsync - lands in none of
        // them and is reported separately as LastCpuAcquireWaitMs.
        Diff[0] = Ticks[1] - Ticks[0];
        Diff[1] = Ticks[2] - Ticks[1];
        Diff[2] = Ticks[3] - Ticks[2];
        Diff[3] = Ticks[5] - Ticks[4];
        // Mask the differences afterwards: masking each tick separately breaks
        // the deltas whenever the counter wrapped between two queries.
        if (GlobalRenderer.TimestampValidBits > 0 && GlobalRenderer.TimestampValidBits < 64)
        {
                U64 Mask = ((U64)1 << GlobalRenderer.TimestampValidBits) - 1;

                for (I = 0; I < RENDERER_ARRAY_COUNT(Diff); ++I)
                {
                        Diff[I] &= Mask;
                }
        }
        Scale = GlobalRenderer.TimestampPeriod / 1000000.0f; // timestamp ticks to milliseconds
        Output->Stats.GpuGBufferMs = (F32)Diff[0] * Scale;
        Output->Stats.GpuBinningMs = (F32)Diff[1] * Scale;
        Output->Stats.GpuLightingMs = (F32)Diff[2] * Scale;
        Output->Stats.GpuCompositionMs = (F32)Diff[3] * Scale;
        // The GPU busy time is the sum of the pass times; the acquire stall
        // between the batches is deliberately not part of it.
        Output->Stats.LastGpuFrameMs = (F32)(Diff[0] + Diff[1] + Diff[2] + Diff[3]) * Scale;
        Output->Stats.SmoothedGpuFrameMs = RendererFrame_Smooth(Output->Stats.SmoothedGpuFrameMs, Output->Stats.LastGpuFrameMs);
}

// Fill the frame uniform and the per-frame light buffer (view space)

static void RendererFrame_WriteUniforms(RendererOutput* Output, const RendererCamera* Camera, const RendererEnvironment* Environment, const RendererLight* Lights, U32 LightCount)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        RendererGpuFrame* Uniform = (RendererGpuFrame*)Frame->FrameUniform.Mapped;
        RendererGpuLight* GpuLights = (RendererGpuLight*)Frame->LightBuffer.Mapped;
        F32 Up[3] = { 0.0f, 1.0f, 0.0f };
        U32 I;

        RendererMathLookAt(Uniform->View, Camera->Position, Camera->Target, Up);
        RendererMathPerspective(Uniform->Proj, Camera->FovYRadians, (F32)Output->Width / (F32)Output->Height, Camera->NearZ, Camera->FarZ);
        // a shifted projection center: the view axis projects onto
        // +CenterOffset instead of the NDC origin (m[8] = -Ox, m[9] = -Oy of
        // the standard perspective matrix), so the editor can keep the orbit
        // target in the middle of the visible viewport
        Uniform->Proj[8] = -Camera->CenterOffset[0];
        Uniform->Proj[9] = -Camera->CenterOffset[1];
        // ViewProj must be Proj * View: GBuffer.vert evaluates
        // ViewProj * Model * pos, so the view transform has to be applied to
        // world space first and the projection last. The previous
        // View * Proj order projected world coordinates directly and pushed
        // every vertex outside the clip volume (0/216 vertices inside), so
        // the G-buffer stayed at its clear value and the screen was black.
        RendererMathMultiply(Uniform->ViewProj, Uniform->Proj, Uniform->View);
        if (!RendererMathInverse(Uniform->InvProj, Uniform->Proj))
        {
                memset(Uniform->InvProj, 0, sizeof(Uniform->InvProj)); // unreachable for a valid camera
        }
        if (!RendererMathInverse(Uniform->InvView, Uniform->View))
        {
                memset(Uniform->InvView, 0, sizeof(Uniform->InvView)); // unreachable for a valid camera
        }
        Uniform->ClusterGrid[0] = (F32)Output->Cluster.GridX;
        Uniform->ClusterGrid[1] = (F32)Output->Cluster.GridY;
        Uniform->ClusterGrid[2] = (F32)Output->Cluster.GridZ;
        Uniform->ClusterGrid[3] = (F32)Output->Cluster.ClusterCount;
        Uniform->ClusterParams[0] = Camera->NearZ;
        Uniform->ClusterParams[1] = Camera->FarZ;
        Uniform->ClusterParams[2] = (F32)Output->Cluster.GridZ / logf(Camera->FarZ / Camera->NearZ); // slice scale
        Uniform->ClusterParams[3] = 0.0f;
        Uniform->ViewPosition[0] = Camera->Position[0];
        Uniform->ViewPosition[1] = Camera->Position[1];
        Uniform->ViewPosition[2] = Camera->Position[2];
        Uniform->ViewPosition[3] = 0.0f;

        if (Environment)
        {
                F32* View = Uniform->View;

                Uniform->Ambient[0] = Environment->AmbientColor[0];
                Uniform->Ambient[1] = Environment->AmbientColor[1];
                Uniform->Ambient[2] = Environment->AmbientColor[2];
                Uniform->Ambient[3] = 0.0f;
                // rotate the sun direction into view space (w = 0)
                Uniform->SunDirection[0] = View[0] * Environment->SunDirection[0] + View[4] * Environment->SunDirection[1] + View[8] * Environment->SunDirection[2];
                Uniform->SunDirection[1] = View[1] * Environment->SunDirection[0] + View[5] * Environment->SunDirection[1] + View[9] * Environment->SunDirection[2];
                Uniform->SunDirection[2] = View[2] * Environment->SunDirection[0] + View[6] * Environment->SunDirection[1] + View[10] * Environment->SunDirection[2];
                Uniform->SunDirection[3] = 0.0f;
                Uniform->SunColor[0] = Environment->SunColor[0];
                Uniform->SunColor[1] = Environment->SunColor[1];
                Uniform->SunColor[2] = Environment->SunColor[2];
                Uniform->SunColor[3] = 0.0f;
                Uniform->Params[1] = Environment->Exposure;
                // the shadow cascade: an ortho box around the camera target,
                // looked at from far up the sun direction. A degenerate sun
                // (zero color or direction) gets the identity and the
                // lighting pass skips the lookup.
                {
                        F32 Length = sqrtf(Environment->SunDirection[0] * Environment->SunDirection[0]
                                + Environment->SunDirection[1] * Environment->SunDirection[1]
                                + Environment->SunDirection[2] * Environment->SunDirection[2]);
                        F32 SunColor2 = Environment->SunColor[0] * Environment->SunColor[0]
                                + Environment->SunColor[1] * Environment->SunColor[1]
                                + Environment->SunColor[2] * Environment->SunColor[2];

                        if (SunColor2 > 0.0f && Length > 1e-6f)
                        {
                                F32 ToSun[3] = { -Environment->SunDirection[0] / Length, -Environment->SunDirection[1] / Length, -Environment->SunDirection[2] / Length };
                                F32 Eye[3] = {
                                        Camera->Target[0] + ToSun[0] * RENDERER_SHADOW_DISTANCE,
                                        Camera->Target[1] + ToSun[1] * RENDERER_SHADOW_DISTANCE,
                                        Camera->Target[2] + ToSun[2] * RENDERER_SHADOW_DISTANCE
                                };
                                F32 SunView[16];
                                F32 SunProj[16];

                                RendererMathLookAt(SunView, Eye, Camera->Target, Up);
                                RendererMathOrtho(SunProj, -RENDERER_SHADOW_EXTENT, RENDERER_SHADOW_EXTENT,
                                        -RENDERER_SHADOW_EXTENT, RENDERER_SHADOW_EXTENT, 1.0f, RENDERER_SHADOW_DISTANCE * 2.0f);
                                RendererMathMultiply(Uniform->SunViewProj, SunProj, SunView);
                        }
                        else
                        {
                                RendererMathIdentity(Uniform->SunViewProj);
                        }
                }
        }
        else
        {
                Uniform->Ambient[0] = 0.0f;
                Uniform->Ambient[1] = 0.0f;
                Uniform->Ambient[2] = 0.0f;
                Uniform->Ambient[3] = 0.0f;
                memset(Uniform->SunDirection, 0, sizeof(Uniform->SunDirection));
                memset(Uniform->SunColor, 0, sizeof(Uniform->SunColor));
                RendererMathIdentity(Uniform->SunViewProj);
                Uniform->Params[1] = 1.0f;
        }
        Uniform->Params[0] = (F32)LightCount;
        Uniform->Params[2] = (F32)Output->Width; // the binning shader clips the last tile to the screen
        Uniform->Params[3] = (F32)Output->Height;

        for (I = 0; I < LightCount; ++I)
        {
                RendererGpuLight* Gpu = &GpuLights[I];
                F32 ViewPosition[3];

                RendererMathTransformPoint(Uniform->View, Lights[I].Position, ViewPosition);
                Gpu->PositionRadius[0] = ViewPosition[0];
                Gpu->PositionRadius[1] = ViewPosition[1];
                Gpu->PositionRadius[2] = ViewPosition[2];
                Gpu->PositionRadius[3] = Lights[I].Radius > 0.0f ? Lights[I].Radius : 0.1f;
                Gpu->ColorIntensity[0] = Lights[I].Color[0];
                Gpu->ColorIntensity[1] = Lights[I].Color[1];
                Gpu->ColorIntensity[2] = Lights[I].Color[2];
                Gpu->ColorIntensity[3] = Lights[I].Intensity;
        }
}

// Rebuild the swapchain and the render targets for the current window size.
// The new objects are created before the old ones are retired (the old
// swapchain is passed as oldSwapchain), so a transient failure - one
// OUT_OF_DEVICE_MEMORY or a lost surface notification - leaves the previous
// targets in place and the next BeginFrame simply retries instead of failing
// forever.

static Bool RendererFrame_RecreateTargets(RendererOutput* Output)
{
        VkSwapchainKHR OldSwapchain;
        VkImage OldImages[RENDERER_MAX_SWAPCHAIN_IMAGES];
        VkImageView OldViews[RENDERER_MAX_SWAPCHAIN_IMAGES];
        VkSemaphore OldSemaphores[RENDERER_MAX_SWAPCHAIN_IMAGES];
        RendererImage OldAlbedo;
        RendererImage OldNormal;
        RendererImage OldDepth;
        RendererImage OldHdr;
        RendererClusterGrid OldCluster;
        U32 OldImageCount;
        U32 OldWidth;
        U32 OldHeight;
        VkFormat OldFormat;
        Bool FormatChanged;
        I32 WindowWidth = 0;
        I32 WindowHeight = 0;
        U32 I;

        if (Vk.DeviceWaitIdle(GlobalRenderer.Device) != VK_SUCCESS)
        {
                return false; // device lost: destroying and recreating cannot succeed either
        }
        UiWindow_GetFramebufferSize(Output->Window, &WindowWidth, &WindowHeight);
        if (WindowWidth <= 0 || WindowHeight <= 0)
        {
                return false; // minimized or gone: skipped until the window is back
        }
        if (!RendererSwapchain_ChooseSurfaceFormat(Output))
        {
                return false;
        }

        // Snapshot the previous targets: restored untouched if anything below
        // fails, so the module never ends up without a working swapchain.
        OldSwapchain = Output->Swapchain;
        OldImageCount = Output->ImageCount;
        OldWidth = Output->Width;
        OldHeight = Output->Height;
        OldFormat = Output->SwapchainFormat;
        memcpy(OldImages, Output->SwapchainImages, sizeof(OldImages));
        memcpy(OldViews, Output->SwapchainViews, sizeof(OldViews));
        memcpy(OldSemaphores, Output->RenderSemaphores, sizeof(OldSemaphores));
        OldAlbedo = Output->Albedo;
        OldNormal = Output->Normal;
        OldDepth = Output->Depth;
        OldHdr = Output->Hdr;
        OldCluster = Output->Cluster;

        memset(Output->SwapchainImages, 0, sizeof(Output->SwapchainImages));
        memset(Output->SwapchainViews, 0, sizeof(Output->SwapchainViews));
        memset(Output->RenderSemaphores, 0, sizeof(Output->RenderSemaphores));
        memset(&Output->Albedo, 0, sizeof(Output->Albedo));
        memset(&Output->Normal, 0, sizeof(Output->Normal));
        memset(&Output->Depth, 0, sizeof(Output->Depth));
        memset(&Output->Hdr, 0, sizeof(Output->Hdr));
        memset(&Output->Cluster, 0, sizeof(Output->Cluster));
        Output->Swapchain = VK_NULL_HANDLE;
        Output->ImageCount = 0;
        Output->Width = (U32)WindowWidth;
        Output->Height = (U32)WindowHeight;

        // a format change rebuilds both swapchain-consuming pipelines; the
        // composition recreate updates PipelineFormat, so the check runs once
        FormatChanged = Output->SwapchainFormat != Output->PipelineFormat;
        if (!RendererSwapchain_CreateTargets(Output, OldSwapchain)
                || (FormatChanged
                && !RendererPipeline_RecreateCompositionPipeline(Output, Output->SwapchainFormat))
                || (FormatChanged
                && !RendererPipeline_RecreateUiPipeline(Output, Output->SwapchainFormat)))
        {
                // Drop the half-created new objects and put the snapshot back.
                RendererSwapchain_DestroyTargets(Output);
                Output->Swapchain = OldSwapchain;
                Output->ImageCount = OldImageCount;
                Output->Width = OldWidth;
                Output->Height = OldHeight;
                Output->SwapchainFormat = OldFormat;
                memcpy(Output->SwapchainImages, OldImages, sizeof(OldImages));
                memcpy(Output->SwapchainViews, OldViews, sizeof(OldViews));
                memcpy(Output->RenderSemaphores, OldSemaphores, sizeof(OldSemaphores));
                Output->Albedo = OldAlbedo;
                Output->Normal = OldNormal;
                Output->Depth = OldDepth;
                Output->Hdr = OldHdr;
                Output->Cluster = OldCluster;
                RendererPipeline_UpdateDescriptors(Output);
                Output->Stats.ClusterCount = Output->Cluster.ClusterCount;
                Output->Stats.Width = Output->Width;
                Output->Stats.Height = Output->Height;
                return false; // the old swapchain was retired by the create attempt: the acquire below reports out of date and the next frame retries
        }

        // Retire the snapshot: everything was idle since the wait above.
        RendererMemory_DestroyBuffer(&OldCluster.Lights);
        RendererMemory_DestroyImage(&OldHdr);
        RendererMemory_DestroyImage(&OldDepth);
        RendererMemory_DestroyImage(&OldNormal);
        RendererMemory_DestroyImage(&OldAlbedo);
        for (I = 0; I < OldImageCount; ++I)
        {
                if (OldViews[I] != VK_NULL_HANDLE)
                {
                        Vk.DestroyImageView(GlobalRenderer.Device, OldViews[I], NULL);
                }
                if (OldSemaphores[I] != VK_NULL_HANDLE)
                {
                        Vk.DestroySemaphore(GlobalRenderer.Device, OldSemaphores[I], NULL);
                }
        }
        if (OldSwapchain != VK_NULL_HANDLE)
        {
                Vk.DestroySwapchainKHR(GlobalRenderer.Device, OldSwapchain, NULL);
        }
        return true;
}

// Frame API

Bool RendererOutput_BeginFrame(RendererOutput* Output, const RendererCamera* Camera, const RendererEnvironment* Environment, const RendererLight* Lights, U32 LightCount)
{
        RendererFrame* Frame;
        VkResult Result;
        I32 WindowWidth = 0;
        I32 WindowHeight = 0;
        F64 WaitStart;

        if (!GlobalRenderer.Initialized || Output == NULL || Output->Swapchain == VK_NULL_HANDLE || Camera == NULL
                || Camera->NearZ <= 0.0f || Camera->FarZ <= Camera->NearZ || Camera->FovYRadians <= 0.0f)
        {
                return false;
        }
        if (Output->FrameBegun)
        {
                return false;
        }
        if (LightCount > RENDERER_MAX_LIGHTS)
        {
                LightCount = RENDERER_MAX_LIGHTS; // the rest is silently dropped
        }
        if (LightCount > 0 && Lights == NULL)
        {
                LightCount = 0; // a NULL array with a nonzero count must not reach WriteUniforms
        }
        Output->Stats.LightCount = LightCount;
        Output->LastFrameStart = RendererFrame_Clock(); // before the waits, so the CPU time includes frame pacing

        UiWindow_GetFramebufferSize(Output->Window, &WindowWidth, &WindowHeight);
        if (WindowWidth <= 0 || WindowHeight <= 0)
        {
                // minimized: frame skipped, nothing submitted, no fence state touched
                Output->FrameBegun = true;
                Output->FrameValid = false;
                return true;
        }
        if (Output->Recreate || (U32)WindowWidth != Output->Width || (U32)WindowHeight != Output->Height)
        {
                if (!RendererFrame_RecreateTargets(Output))
                {
                        return false; // the previous targets were restored: the next BeginFrame retries
                }
                Output->Recreate = false;
        }

        Frame = &Output->Frames[Output->FrameIndex];
        WaitStart = RendererFrame_Clock();
        if (!RendererFrame_WaitForFrameSlot(Frame))
        {
                return false;
        }
        Output->Stats.LastCpuFenceWaitMs = RendererFrame_ClockMs(WaitStart);
        Output->Stats.SmoothedCpuFenceWaitMs = RendererFrame_Smooth(Output->Stats.SmoothedCpuFenceWaitMs, Output->Stats.LastCpuFenceWaitMs);
        // One queue, submissions execute in order: the slot fence that just
        // signaled was last used by the submission FrameSlotCount frames ago,
        // so everything up to that one has finished. The deferred deletions
        // key off this serial (RendererMemory.c).
        if (Output->SubmissionSerial >= Output->FrameSlotCount)
        {
                U32 Completed = Output->SubmissionSerial + 1 - Output->FrameSlotCount;

                if (Completed > Output->CompletedSerial)
                {
                        Output->CompletedSerial = Completed;
                }
        }
        RendererFrame_ReadTimestamps(Output); // the fence wait above guarantees the slot's submitted command buffer has completed
        Vk.ResetFences(GlobalRenderer.Device, 1, &Frame->Fence);
        RendererFrame_WriteUniforms(Output, Camera, Environment, Lights, LightCount);

        WaitStart = RendererFrame_Clock();
        Result = Vk.AcquireNextImageKHR(GlobalRenderer.Device, Output->Swapchain, UINT64_MAX, Frame->AcquireSemaphore, VK_NULL_HANDLE, &Output->ImageIndex);
        if (Result == VK_ERROR_OUT_OF_DATE_KHR)
        {
                if (!RendererFrame_RecreateTargets(Output))
                {
                        RendererFrame_SignalFence(Frame, false); // keep the fence invariant: it was reset above
                        return false;
                }
                Result = Vk.AcquireNextImageKHR(GlobalRenderer.Device, Output->Swapchain, UINT64_MAX, Frame->AcquireSemaphore, VK_NULL_HANDLE, &Output->ImageIndex);
                if (Result == VK_SUCCESS || Result == VK_SUBOPTIMAL_KHR)
                {
                        // The recreate changed the width, height, aspect and the
                        // cluster grid: the uniforms written above describe the
                        // retired targets (the lighting shader could read past the
                        // new cluster buffer for a frame). Write them again.
                        RendererFrame_WriteUniforms(Output, Camera, Environment, Lights, LightCount);
                }
        }
        Output->Stats.LastCpuAcquireWaitMs = RendererFrame_ClockMs(WaitStart);
        Output->Stats.SmoothedCpuAcquireWaitMs = RendererFrame_Smooth(Output->Stats.SmoothedCpuAcquireWaitMs, Output->Stats.LastCpuAcquireWaitMs);
        if (Result != VK_SUCCESS && Result != VK_SUBOPTIMAL_KHR)
        {
                RendererFrame_SignalFence(Frame, false);
                return false;
        }
        if (Result == VK_SUBOPTIMAL_KHR)
        {
                Output->Recreate = true;
        }
        Output->DrawCount = 0;
        Output->UiBatchCount = 0;
        Output->UiVertexCount = 0;
        Output->UiIndexCount = 0;
        Output->FrameBegun = true;
        Output->FrameValid = true;
        return true;
}

Bool RendererOutput_DrawMesh(RendererOutput* Output, const RendererMesh* Mesh, const F32 Transform[16])
{
        if (!GlobalRenderer.Initialized || Output == NULL || Mesh == NULL || Transform == NULL
                || !Output->FrameBegun || !Output->FrameValid)
        {
                return false;
        }
        if (Output->DrawCount >= Output->DrawCapacity)
        {
                U32 NewCapacity = Output->DrawCapacity * 2;
                RendererDraw* NewDraws;

                if (NewCapacity == 0)
                {
                        NewCapacity = 256;
                }
                NewDraws = (RendererDraw*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)NewCapacity * sizeof(RendererDraw), MemoryTagRenderer);
                if (NewDraws == NULL)
                {
                        return false;
                }
                if (Output->Draws && Output->DrawCount > 0)
                {
                        memcpy(NewDraws, Output->Draws, (USize)Output->DrawCount * sizeof(RendererDraw));
                }
                if (Output->Draws)
                {
                        MemoryGp_Free(GlobalRenderer.Gp, Output->Draws);
                }
                Output->Draws = NewDraws;
                Output->DrawCapacity = NewCapacity;
        }
        Output->Draws[Output->DrawCount].Mesh = Mesh;
        memcpy(Output->Draws[Output->DrawCount].Model, Transform, sizeof(F32) * 16);
        ++Output->DrawCount;
        return true;
}

// UI overlay staging of the current frame. Everything grows lazily in the
// module gp; a call with the texture and clip of the last batch appends to
// it, anything else opens a new one.

Bool RendererOutput_DrawUiQuads(RendererOutput* Output, const RendererUiVertex* Vertices, U32 VertexCount, const U32* Indices, U32 IndexCount, RendererTexture* Texture, RendererUiRect Clip)
{
        RendererUiBatch* Batch;

        if (!GlobalRenderer.Initialized || Output == NULL || !Output->FrameBegun || !Output->FrameValid
                || Vertices == NULL || VertexCount == 0 || Indices == NULL || IndexCount == 0)
        {
                return false;
        }
        if (Output->UiBatchCount >= RENDERER_UI_MAX_BATCHES)
        {
                return false; // the batch table is a fixed per-slot descriptor budget
        }
        if (Clip.Width <= 0 || Clip.Height <= 0)
        {
                // a zero rect clips to the whole output
                Clip.X = 0;
                Clip.Y = 0;
                Clip.Width = (I32)Output->Width;
                Clip.Height = (I32)Output->Height;
        }
        if (Output->UiVertexCount + VertexCount < Output->UiVertexCount
                || Output->UiIndexCount + IndexCount < Output->UiIndexCount)
        {
                return false; // the U32 staging cannot hold the batch
        }
        // grow the host staging (the batch table in small steps, the vertex
        // and index arrays by doubling)
        if (Output->UiBatchCapacity < Output->UiBatchCount + 1)
        {
                U32 NewCapacity = Output->UiBatchCapacity ? Output->UiBatchCapacity * 2 : 16;
                RendererUiBatch* NewBatches;

                if (NewCapacity > RENDERER_UI_MAX_BATCHES)
                {
                        NewCapacity = RENDERER_UI_MAX_BATCHES;
                }
                NewBatches = (RendererUiBatch*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)NewCapacity * sizeof(RendererUiBatch), MemoryTagRenderer);
                if (NewBatches == NULL)
                {
                        return false;
                }
                if (Output->UiBatches && Output->UiBatchCount > 0)
                {
                        memcpy(NewBatches, Output->UiBatches, (USize)Output->UiBatchCount * sizeof(RendererUiBatch));
                }
                if (Output->UiBatches)
                {
                        MemoryGp_Free(GlobalRenderer.Gp, Output->UiBatches);
                }
                Output->UiBatches = NewBatches;
                Output->UiBatchCapacity = NewCapacity;
        }
        if (Output->UiVertexCapacity < Output->UiVertexCount + VertexCount)
        {
                U32 NewCapacity = Output->UiVertexCapacity ? Output->UiVertexCapacity : RENDERER_UI_INITIAL_VERTICES;
                RendererUiVertex* NewVertices;

                while (NewCapacity < Output->UiVertexCount + VertexCount)
                {
                        NewCapacity *= 2;
                }
                NewVertices = (RendererUiVertex*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)NewCapacity * sizeof(RendererUiVertex), MemoryTagRenderer);
                if (NewVertices == NULL)
                {
                        return false;
                }
                if (Output->UiVertices && Output->UiVertexCount > 0)
                {
                        memcpy(NewVertices, Output->UiVertices, (USize)Output->UiVertexCount * sizeof(RendererUiVertex));
                }
                if (Output->UiVertices)
                {
                        MemoryGp_Free(GlobalRenderer.Gp, Output->UiVertices);
                }
                Output->UiVertices = NewVertices;
                Output->UiVertexCapacity = NewCapacity;
        }
        if (Output->UiIndexCapacity < Output->UiIndexCount + IndexCount)
        {
                U32 NewCapacity = Output->UiIndexCapacity ? Output->UiIndexCapacity : RENDERER_UI_INITIAL_INDICES;
                U32* NewIndices;

                while (NewCapacity < Output->UiIndexCount + IndexCount)
                {
                        NewCapacity *= 2;
                }
                NewIndices = (U32*)MemoryGp_Alloc(GlobalRenderer.Gp, (ISize)NewCapacity * sizeof(U32), MemoryTagRenderer);
                if (NewIndices == NULL)
                {
                        return false;
                }
                if (Output->UiIndices && Output->UiIndexCount > 0)
                {
                        memcpy(NewIndices, Output->UiIndices, (USize)Output->UiIndexCount * sizeof(U32));
                }
                if (Output->UiIndices)
                {
                        MemoryGp_Free(GlobalRenderer.Gp, Output->UiIndices);
                }
                Output->UiIndices = NewIndices;
                Output->UiIndexCapacity = NewCapacity;
        }
        // consecutive calls with the same texture and clip merge; the
        // incoming indices are zero-based per call, so a merge rebases them
        // onto the vertices the batch already holds
        Batch = Output->UiBatchCount > 0 ? &Output->UiBatches[Output->UiBatchCount - 1] : NULL;
        if (Batch == NULL || Batch->Texture != Texture || Batch->Clip.X != Clip.X || Batch->Clip.Y != Clip.Y
                || Batch->Clip.Width != Clip.Width || Batch->Clip.Height != Clip.Height)
        {
                Batch = &Output->UiBatches[Output->UiBatchCount];
                Batch->Texture = Texture;
                Batch->Clip = Clip;
                Batch->VertexOffset = Output->UiVertexCount;
                Batch->VertexCount = 0;
                Batch->IndexOffset = Output->UiIndexCount;
                Batch->IndexCount = 0;
                ++Output->UiBatchCount;
        }
        {
                U32 Base = Output->UiVertexCount - Batch->VertexOffset;
                U32 K;

                memcpy(Output->UiVertices + Output->UiVertexCount, Vertices, (USize)VertexCount * sizeof(RendererUiVertex));
                for (K = 0; K < IndexCount; ++K)
                {
                        Output->UiIndices[Output->UiIndexCount + K] = Indices[K] + Base;
                }
        }
        Output->UiVertexCount += VertexCount;
        Output->UiIndexCount += IndexCount;
        Batch->VertexCount += VertexCount;
        Batch->IndexCount += IndexCount;
        return true;
}

Bool RendererOutput_EndFrame(RendererOutput* Output)
{
        Bool Success;

        if (!GlobalRenderer.Initialized || Output == NULL || !Output->FrameBegun)
        {
                return false;
        }
        Output->FrameBegun = false;
        if (!Output->FrameValid)
        {
                return true; // minimized frame: nothing recorded, nothing submitted
        }
        Success = RendererFrame_Record(Output) && RendererFrame_RecordComposition(Output);
        if (Success)
        {
                Success = RendererFrame_Submit(Output);
        }
        else
        {
                RendererFrame_SignalFence(&Output->Frames[Output->FrameIndex], true); // keep the fence invariant
        }
        Output->Stats.DrawCalls = Output->DrawCount;
        Output->Stats.FrameCount = Success ? Output->Stats.FrameCount + 1 : Output->Stats.FrameCount;
        Output->Stats.ClusterCount = Output->Cluster.ClusterCount;
        Output->Stats.LastCpuFrameMs = RendererFrame_ClockMs(Output->LastFrameStart);
        Output->Stats.SmoothedCpuFrameMs = RendererFrame_Smooth(Output->Stats.SmoothedCpuFrameMs, Output->Stats.LastCpuFrameMs);
        Output->FrameIndex = (Output->FrameIndex + 1) % Output->FrameSlotCount;
        return Success;
}

Bool RendererOutput_SetVsync(RendererOutput* Output, Bool Vsync)
{
        if (!GlobalRenderer.Initialized || Output == NULL || Output->Swapchain == VK_NULL_HANDLE)
        {
                return false;
        }
        if (Output->PresentModeHasVsync != Vsync)
        {
                Output->PresentModeHasVsync = Vsync;
                Output->Recreate = true; // the swapchain is rebuilt with the new present mode at the next BeginFrame (the pipelines stay)
        }
        return true;
}

Bool RendererOutput_GetStats(const RendererOutput* Output, RendererStats* Out)
{
        if (Output == NULL || Out == NULL)
        {
                return false;
        }
        *Out = Output->Stats;
        return true;
}

// Command recording

/* Frustum cull and sort the draw list in place. The planes come from the
* frame ViewProj written into the mapped uniform (six rows of the clip
* matrix); a draw survives when its mesh bounds, transformed by the model
* matrix, touch the frustum. The survivors sort by G-buffer variant, then
* mesh, so the pass records one pipeline bind and one vertex bind per run
* of the sorted list instead of per draw. */

static int RendererFrame_DrawCompare(const void* A, const void* B)
{
        const RendererDraw* Left = (const RendererDraw*)A;
        const RendererDraw* Right = (const RendererDraw*)B;

        if (Left->Mesh->GBufferVariant != Right->Mesh->GBufferVariant)
        {
                return Left->Mesh->GBufferVariant < Right->Mesh->GBufferVariant ? -1 : 1;
        }
        if (Left->Mesh != Right->Mesh)
        {
                return (USize)Left->Mesh < (USize)Right->Mesh ? -1 : 1;
        }
        return 0;
}

static void RendererFrame_PrepareDraws(RendererOutput* Output)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        const RendererGpuFrame* Uniform = (const RendererGpuFrame*)Frame->FrameUniform.Mapped;
        const F32* M = Uniform->ViewProj;
        // six frustum planes: each row combination (a, b, c, d) keeps points
        // with a*x + b*y + c*z + d*w >= 0 inside (column-major M: row R is
        // M[0+R], M[4+R], M[8+R], M[12+R])
        F32 Planes[6][4];
        U32 Kept = 0;
        U32 I;
        U32 P;

        for (P = 0; P < 4; ++P)
        {
                Planes[0][P] = M[P * 4 + 0] + M[P * 4 + 3]; // left: w + x
                Planes[1][P] = M[P * 4 + 3] - M[P * 4 + 0]; // right: w - x
                Planes[2][P] = M[P * 4 + 1] + M[P * 4 + 3]; // bottom: w + y
                Planes[3][P] = M[P * 4 + 3] - M[P * 4 + 1]; // top: w - y
                Planes[4][P] = M[P * 4 + 2]; // near: z >= 0
                Planes[5][P] = M[P * 4 + 3] - M[P * 4 + 2]; // far: w - z
        }
        for (I = 0; I < Output->DrawCount; ++I)
        {
                RendererDraw* Draw = &Output->Draws[I];
                const F32* Model = Draw->Model;
                Bool Outside = false;
                U32 C;
                U32 P;

                // transform the mesh bounds into world space (8 corners,
                // exact for any rotation) and drop the draw when one frustum
                // plane has every corner on its negative side
                for (P = 0; P < 6 && !Outside; ++P)
                {
                        Bool AnyInside = false;

                        for (C = 0; C < 8; ++C)
                        {
                                F32 Ox = (C & 1) ? Draw->Mesh->Max[0] : Draw->Mesh->Min[0];
                                F32 Oy = (C & 2) ? Draw->Mesh->Max[1] : Draw->Mesh->Min[1];
                                F32 Oz = (C & 4) ? Draw->Mesh->Max[2] : Draw->Mesh->Min[2];
                                F32 X = Model[0] * Ox + Model[4] * Oy + Model[8] * Oz + Model[12];
                                F32 Y = Model[1] * Ox + Model[5] * Oy + Model[9] * Oz + Model[13];
                                F32 Z = Model[2] * Ox + Model[6] * Oy + Model[10] * Oz + Model[14];

                                if (Planes[P][0] * X + Planes[P][1] * Y + Planes[P][2] * Z + Planes[P][3] >= 0.0f)
                                {
                                        AnyInside = true;
                                        break;
                                }
                        }
                        if (!AnyInside)
                        {
                                Outside = true;
                        }
                }
                if (Outside)
                {
                        continue;
                }
                Output->Draws[Kept++] = Output->Draws[I];
        }
        Output->DrawCount = Kept;
        qsort(Output->Draws, (USize)Kept, sizeof(RendererDraw), RendererFrame_DrawCompare);
}

Bool RendererFrame_Record(RendererOutput* Output)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        VkCommandBuffer Command = Frame->Command;
        VkCommandBufferBeginInfo BeginInfo;
        VkImageMemoryBarrier2 ImageBarriers[4];
        VkBufferMemoryBarrier2 BufferBarriers[1];
        VkDependencyInfo Dependency;
        VkClearValue ClearValues[3];
        VkRenderingAttachmentInfo ColorAttachments[2];
        VkRenderingAttachmentInfo DepthAttachment;
        VkRenderingInfo RenderingInfo;
        VkViewport Viewport;
        VkRect2D Scissor;

        Vk.ResetCommandBuffer(Command, 0);
        memset(&BeginInfo, 0, sizeof(BeginInfo));
        BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (Vk.BeginCommandBuffer(Command, &BeginInfo) != VK_SUCCESS)
        {
                return false;
        }

        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                U32 First = Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES;

                Vk.CmdResetQueryPool(Command, Output->TimestampPool, First, RENDERER_TIMESTAMP_QUERIES);
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, Output->TimestampPool, First + 0);
        }

        // (0) stream texture uploads: replace the contents of every texture
        // whose background decode finished, inside this frame's command
        // buffer (the barriers order against the frames still in flight
        // that sample the images) and paced by the upload budget
        RendererStreaming_Record(Output, Command);

        // (1) cull the draw list against the camera frustum and sort it by
        // pipeline and mesh (both passes below consume the prepared list;
        // the shadow time lands in the G-buffer timestamp pair)
        RendererFrame_PrepareDraws(Output);

        // (2) the sun shadow cascade: depth only, cleared every frame (the
        // UNDEFINED old layout discards exactly what the clear throws away).
        // The src stages cover the previous frame's shadow write and the
        // lighting compute that read the map while this frame was recording.
        {
                VkImageMemoryBarrier2 ShadowBarrier;

                memset(&ShadowBarrier, 0, sizeof(ShadowBarrier));
                ShadowBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                ShadowBarrier.srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                ShadowBarrier.srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
                ShadowBarrier.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                ShadowBarrier.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                ShadowBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                ShadowBarrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
                ShadowBarrier.image = Output->Shadow.Image;
                ShadowBarrier.subresourceRange.aspectMask = RendererCore_DepthBarrierAspect();
                ShadowBarrier.subresourceRange.levelCount = 1;
                ShadowBarrier.subresourceRange.layerCount = 1;
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 1;
                Dependency.pImageMemoryBarriers = &ShadowBarrier;
                Vk.CmdPipelineBarrier2(Command, &Dependency);
        }
        {
                VkClearValue ShadowClear;
                VkRenderingAttachmentInfo ShadowAttachment;
                VkRenderingInfo ShadowRendering;
                VkViewport ShadowViewport;
                VkRect2D ShadowScissor;

                memset(&ShadowClear, 0, sizeof(ShadowClear));
                ShadowClear.depthStencil.depth = 1.0f;
                memset(&ShadowAttachment, 0, sizeof(ShadowAttachment));
                ShadowAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                ShadowAttachment.imageView = Output->Shadow.View;
                ShadowAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
                ShadowAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                ShadowAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                ShadowAttachment.clearValue = ShadowClear;
                memset(&ShadowRendering, 0, sizeof(ShadowRendering));
                ShadowRendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
                ShadowRendering.renderArea.extent.width = RENDERER_SHADOW_SIZE;
                ShadowRendering.renderArea.extent.height = RENDERER_SHADOW_SIZE;
                ShadowRendering.layerCount = 1;
                ShadowRendering.pDepthAttachment = &ShadowAttachment;
                Vk.CmdBeginRendering(Command, &ShadowRendering);
                ShadowViewport.x = 0.0f;
                ShadowViewport.y = 0.0f;
                ShadowViewport.width = (F32)RENDERER_SHADOW_SIZE;
                ShadowViewport.height = (F32)RENDERER_SHADOW_SIZE;
                ShadowViewport.minDepth = 0.0f;
                ShadowViewport.maxDepth = 1.0f;
                ShadowScissor.offset.x = 0;
                ShadowScissor.offset.y = 0;
                ShadowScissor.extent.width = RENDERER_SHADOW_SIZE;
                ShadowScissor.extent.height = RENDERER_SHADOW_SIZE;
                Vk.CmdSetViewport(Command, 0, 1, &ShadowViewport);
                Vk.CmdSetScissor(Command, 0, 1, &ShadowScissor);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->GBufferPipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
                {
                        U32 I;
                        U32 BoundVariant = (U32)-1;
                        VkDescriptorSet BoundSet = VK_NULL_HANDLE;

                        for (I = 0; I < Output->DrawCount; ++I)
                        {
                                const RendererDraw* Draw = &Output->Draws[I];
                                VkDeviceSize Offset = 0;

                                if (Draw->Mesh->ShadowVariant != BoundVariant)
                                {
                                        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->ShadowPipelines[Draw->Mesh->ShadowVariant]);
                                        BoundVariant = Draw->Mesh->ShadowVariant;
                                }
                                if (Draw->Mesh->MaterialSet != BoundSet)
                                {
                                        if (Draw->Mesh->MaterialSet != VK_NULL_HANDLE)
                                        {
                                                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->GBufferPipelineLayout, 1, 1, &Draw->Mesh->MaterialSet, 0, NULL);
                                        }
                                        BoundSet = Draw->Mesh->MaterialSet;
                                }
                                // the vertex push block of the shadow pass is the
                                // model matrix alone (the first 64 bytes of the
                                // shared vertex range); the textured cutout variant
                                // also reads the fragment block's alpha cutoff
                                Vk.CmdPushConstants(Command, Output->GBufferPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(F32) * 16, Draw->Model);
                                if (Draw->Mesh->MaterialSet != VK_NULL_HANDLE)
                                {
                                        F32 FragmentPush[RENDERER_PUSH_FRAGMENT_FLOATS];

                                        memset(FragmentPush, 0, sizeof(FragmentPush));
                                        FragmentPush[5] = Draw->Mesh->Alpha;
                                        Vk.CmdPushConstants(Command, Output->GBufferPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof(F32) * RENDERER_PUSH_VERTEX_FLOATS, sizeof(FragmentPush), FragmentPush);
                                }
                                Vk.CmdBindVertexBuffers(Command, 0, 1, &Draw->Mesh->VertexBuffer.Buffer, &Offset);
                                Vk.CmdBindIndexBuffer(Command, Draw->Mesh->IndexBuffer.Buffer, 0, VK_INDEX_TYPE_UINT32);
                                Vk.CmdDrawIndexed(Command, Draw->Mesh->IndexCount, 1, 0, 0, 0);
                        }
                }
                Vk.CmdEndRendering(Command);
        }
        {
                VkImageMemoryBarrier2 ShadowBarrier;

                memset(&ShadowBarrier, 0, sizeof(ShadowBarrier));
                ShadowBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                ShadowBarrier.srcStageMask = VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                ShadowBarrier.srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                ShadowBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                ShadowBarrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
                ShadowBarrier.oldLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
                ShadowBarrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
                ShadowBarrier.image = Output->Shadow.Image;
                ShadowBarrier.subresourceRange.aspectMask = RendererCore_DepthBarrierAspect();
                ShadowBarrier.subresourceRange.levelCount = 1;
                ShadowBarrier.subresourceRange.layerCount = 1;
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.imageMemoryBarrierCount = 1;
                Dependency.pImageMemoryBarriers = &ShadowBarrier;
                Vk.CmdPipelineBarrier2(Command, &Dependency);
        }

        // (2) transition the render targets into their write layouts. The src
        // stages cover the previous (still in flight) frame's accesses of the
        // shared targets; the swapchain image is ordered by the acquire
        // semaphore / present chain instead and transitions in the composition
        // command buffer. After the first frame the old layouts are the true
        // ones the previous frame left the images in (SHADER_READ_ONLY), so
        // the contents stay defined for loads; the first frame starts from
        // UNDEFINED, the images' birth layout.
        memset(ImageBarriers, 0, sizeof(ImageBarriers));
        ImageBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[0].srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        ImageBarriers[0].dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        ImageBarriers[0].oldLayout = Output->TargetsUsed ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ImageBarriers[0].image = Output->Albedo.Image;
        ImageBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[0].subresourceRange.levelCount = 1;
        ImageBarriers[0].subresourceRange.layerCount = 1;
        ImageBarriers[1] = ImageBarriers[0];
        ImageBarriers[1].image = Output->Normal.Image;
        ImageBarriers[2].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[2].srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[2].srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[2].dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        ImageBarriers[2].dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        ImageBarriers[2].oldLayout = Output->TargetsUsed ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[2].newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        ImageBarriers[2].image = Output->Depth.Image;
        ImageBarriers[2].subresourceRange.aspectMask = RendererCore_DepthBarrierAspect(); // both aspects for the D24S8 fallback
        ImageBarriers[2].subresourceRange.levelCount = 1;
        ImageBarriers[2].subresourceRange.layerCount = 1;
        ImageBarriers[3].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[3].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        ImageBarriers[3].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[3].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[3].dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        ImageBarriers[3].oldLayout = Output->TargetsUsed ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[3].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageBarriers[3].image = Output->Hdr.Image;
        ImageBarriers[3].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[3].subresourceRange.levelCount = 1;
        ImageBarriers[3].subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 4;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
        // The host writes (uniforms, lights) stay in host-coherent mapped
        // memory: the queue submit makes them available, no barrier needed.
        // The mesh uploads are submitted without a wait (RendererMemory.c):
        // this barrier makes their transfers available to every read below,
        // independent of submission boundaries.
        {
                VkMemoryBarrier2 UploadBarrier;

                memset(&UploadBarrier, 0, sizeof(UploadBarrier));
                UploadBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
                UploadBarrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                UploadBarrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                UploadBarrier.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                UploadBarrier.dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT;
                memset(&Dependency, 0, sizeof(Dependency));
                Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                Dependency.memoryBarrierCount = 1;
                Dependency.pMemoryBarriers = &UploadBarrier;
                Vk.CmdPipelineBarrier2(Command, &Dependency);
        }

        // (3) G-buffer pass
        ClearValues[0].color.float32[0] = 0.0f;
        ClearValues[0].color.float32[1] = 0.0f;
        ClearValues[0].color.float32[2] = 0.0f;
        ClearValues[0].color.float32[3] = 0.0f;
        ClearValues[1] = ClearValues[0];
        ClearValues[1].color.float32[0] = 0.5f; // the octahedral encoding of the
        ClearValues[1].color.float32[1] = 0.5f; // fallback normal (0, 0, 1)
        ClearValues[2].depthStencil.depth = 1.0f;
        ClearValues[2].depthStencil.stencil = 0;
        memset(ColorAttachments, 0, sizeof(ColorAttachments));
        ColorAttachments[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ColorAttachments[0].imageView = Output->Albedo.View;
        ColorAttachments[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ColorAttachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ColorAttachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ColorAttachments[0].clearValue = ClearValues[0];
        ColorAttachments[1].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ColorAttachments[1].imageView = Output->Normal.View;
        ColorAttachments[1].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ColorAttachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ColorAttachments[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ColorAttachments[1].clearValue = ClearValues[1];
        memset(&DepthAttachment, 0, sizeof(DepthAttachment));
        DepthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        DepthAttachment.imageView = Output->Depth.View;
        DepthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        DepthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        DepthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        DepthAttachment.clearValue = ClearValues[2];
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        RenderingInfo.renderArea.extent.width = Output->Width;
        RenderingInfo.renderArea.extent.height = Output->Height;
        RenderingInfo.layerCount = 1;
        RenderingInfo.colorAttachmentCount = 2;
        RenderingInfo.pColorAttachments = ColorAttachments;
        RenderingInfo.pDepthAttachment = &DepthAttachment;
        Vk.CmdBeginRendering(Command, &RenderingInfo);

        Viewport.x = 0.0f;
        Viewport.y = 0.0f;
        Viewport.width = (F32)Output->Width;
        Viewport.height = (F32)Output->Height;
        Viewport.minDepth = 0.0f;
        Viewport.maxDepth = 1.0f;
        Scissor.offset.x = 0;
        Scissor.offset.y = 0;
        Scissor.extent.width = Output->Width;
        Scissor.extent.height = Output->Height;
        Vk.CmdSetViewport(Command, 0, 1, &Viewport);
        Vk.CmdSetScissor(Command, 0, 1, &Scissor);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->GBufferPipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
        {
                U32 I;
                U32 BoundVariant = (U32)-1;
                VkDescriptorSet BoundSet = VK_NULL_HANDLE;

                for (I = 0; I < Output->DrawCount; ++I)
                {
                        const RendererDraw* Draw = &Output->Draws[I];
                        F32 VertexPush[RENDERER_PUSH_VERTEX_FLOATS]; // model matrix + packed normal matrix
                        F32 FragmentPush[RENDERER_PUSH_FRAGMENT_FLOATS]; // base color + material params
                        F32 Normal[9];
                        VkDeviceSize Offset = 0;

                        if (Draw->Mesh->GBufferVariant != BoundVariant)
                        {
                                Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->GBufferPipelines[Draw->Mesh->GBufferVariant]);
                                BoundVariant = Draw->Mesh->GBufferVariant;
                        }
                        if (Draw->Mesh->MaterialSet != BoundSet)
                        {
                                if (Draw->Mesh->MaterialSet != VK_NULL_HANDLE)
                                {
                                        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->GBufferPipelineLayout, 1, 1, &Draw->Mesh->MaterialSet, 0, NULL);
                                }
                                BoundSet = Draw->Mesh->MaterialSet;
                        }
                        memcpy(VertexPush, Draw->Model, sizeof(F32) * 16);
                        RendererMathNormalMatrix(Normal, Draw->Model);
                        memcpy(VertexPush + 16, Normal, sizeof(Normal));
                        FragmentPush[0] = Draw->Mesh->BaseColor[0];
                        FragmentPush[1] = Draw->Mesh->BaseColor[1];
                        FragmentPush[2] = Draw->Mesh->BaseColor[2];
                        FragmentPush[3] = Draw->Mesh->Roughness;
                        FragmentPush[4] = Draw->Mesh->Metallic;
                        FragmentPush[5] = Draw->Mesh->Alpha; // the alpha cutoff of the tested variant
                        Vk.CmdPushConstants(Command, Output->GBufferPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(VertexPush), VertexPush);
                        Vk.CmdPushConstants(Command, Output->GBufferPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof(F32) * RENDERER_PUSH_VERTEX_FLOATS, sizeof(FragmentPush), FragmentPush);
                        Vk.CmdBindVertexBuffers(Command, 0, 1, &Draw->Mesh->VertexBuffer.Buffer, &Offset);
                        Vk.CmdBindIndexBuffer(Command, Draw->Mesh->IndexBuffer.Buffer, 0, VK_INDEX_TYPE_UINT32);
                        Vk.CmdDrawIndexed(Command, Draw->Mesh->IndexCount, 1, 0, 0, 0);
                }
        }
        Vk.CmdEndRendering(Command);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 1);
        }

        // (4) hand the G-buffer to compute. The cluster light lists need no
        // clearing pass: every binning invocation overwrites its cluster's
        // count and the lighting pass never reads past that count. The
        // buffer barrier orders the previous (still in flight) frame's
        // binning writes and lighting reads against this frame's binning
        // writes of the shared list.
        memset(ImageBarriers, 0, sizeof(ImageBarriers));
        ImageBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        ImageBarriers[0].srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        ImageBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ImageBarriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[0].image = Output->Albedo.Image;
        ImageBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[0].subresourceRange.levelCount = 1;
        ImageBarriers[0].subresourceRange.layerCount = 1;
        ImageBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[1].srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        ImageBarriers[1].srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        ImageBarriers[1].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[1].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[1].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ImageBarriers[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[1].image = Output->Normal.Image;
        ImageBarriers[1].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[1].subresourceRange.levelCount = 1;
        ImageBarriers[1].subresourceRange.layerCount = 1;
        ImageBarriers[2].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[2].srcStageMask = VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        ImageBarriers[2].srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        ImageBarriers[2].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[2].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[2].oldLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        ImageBarriers[2].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[2].image = Output->Depth.Image;
        ImageBarriers[2].subresourceRange.aspectMask = RendererCore_DepthBarrierAspect(); // both aspects for the D24S8 fallback
        ImageBarriers[2].subresourceRange.levelCount = 1;
        ImageBarriers[2].subresourceRange.layerCount = 1;
        memset(BufferBarriers, 0, sizeof(BufferBarriers));
        BufferBarriers[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        BufferBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        BufferBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        BufferBarriers[0].buffer = Output->Cluster.Lights.Buffer;
        BufferBarriers[0].size = VK_WHOLE_SIZE;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 3;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Dependency.bufferMemoryBarrierCount = 1;
        Dependency.pBufferMemoryBarriers = BufferBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);

        // (5) light binning: one workgroup covers two tile columns (32
        // invocations, a full warp), so half as many workgroups as tiles.
        // The shader's local invocations are the covered tiles' depth
        // slices: it loads each light once per workgroup, keeps the ones
        // whose depth range reaches a slice, and runs the sphere-vs-AABB
        // test (the boxes are derived from the projection) only for those.
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->BinningPipeline);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->LightingPipelineLayout, 0, 1, &Frame->FrameSet, 0, NULL);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->LightingPipelineLayout, 1, 1, &Output->ComputeSets[Output->FrameIndex], 0, NULL);
        Vk.CmdDispatch(Command, (Output->Cluster.GridX * Output->Cluster.GridY + 1) / 2, 1, 1);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 2);
        }

        // (6) binning results are read by the lighting pass
        memset(BufferBarriers, 0, sizeof(BufferBarriers));
        BufferBarriers[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        BufferBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        BufferBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        BufferBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        BufferBarriers[0].buffer = Output->Cluster.Lights.Buffer;
        BufferBarriers[0].size = VK_WHOLE_SIZE;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.bufferMemoryBarrierCount = 1;
        Dependency.pBufferMemoryBarriers = BufferBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);

        // (7) clustered deferred lighting
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_COMPUTE, Output->LightingPipeline);
        Vk.CmdDispatch(Command, (Output->Width + 7) / 8, (Output->Height + 7) / 8, 1);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 3);
        }

        // (8) HDR to the composition pass
        memset(ImageBarriers, 0, sizeof(ImageBarriers));
        ImageBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ImageBarriers[0].srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        ImageBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        ImageBarriers[0].dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        ImageBarriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        ImageBarriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ImageBarriers[0].image = Output->Hdr.Image;
        ImageBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[0].subresourceRange.levelCount = 1;
        ImageBarriers[0].subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);
        Output->TargetsUsed = true; // the next frame's barriers use the true old layouts
        return Vk.EndCommandBuffer(Command) == VK_SUCCESS;
}

/* Grow (or create) one frame slot's UI staging buffers. The slot fence was
* waited on in BeginFrame, so the old buffers are provably idle and can be
* destroyed in place. Returns the mapped buffers or false on a Vulkan
* failure, in which case the caller skips the overlay of this frame. */

static Bool RendererFrame_GrowUiBuffers(RendererOutput* Output, U32 Slot, U32 VertexCapacity, U32 IndexCapacity)
{
        RendererBuffer* VertexBuffer = &Output->UiVertexBuffers[Slot];
        RendererBuffer* IndexBuffer = &Output->UiIndexBuffers[Slot];
        RendererBuffer NewVertexBuffer;
        RendererBuffer NewIndexBuffer;

        memset(&NewVertexBuffer, 0, sizeof(NewVertexBuffer));
        memset(&NewIndexBuffer, 0, sizeof(NewIndexBuffer));
        if (!RendererMemory_CreateBuffer(&NewVertexBuffer, (VkDeviceSize)VertexCapacity * sizeof(RendererUiVertex),
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                || !RendererMemory_CreateBuffer(&NewIndexBuffer, (VkDeviceSize)IndexCapacity * sizeof(U32),
                VK_BUFFER_USAGE_INDEX_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        {
                RendererMemory_DestroyBuffer(&NewIndexBuffer);
                RendererMemory_DestroyBuffer(&NewVertexBuffer);
                return false;
        }
        RendererMemory_DestroyBuffer(IndexBuffer);
        RendererMemory_DestroyBuffer(VertexBuffer);
        *VertexBuffer = NewVertexBuffer;
        *IndexBuffer = NewIndexBuffer;
        Output->UiVertexCapacityOnDevice[Slot] = VertexCapacity;
        Output->UiIndexCapacityOnDevice[Slot] = IndexCapacity;
        return true;
}

Bool RendererFrame_RecordUi(RendererOutput* Output, VkCommandBuffer Command)
{
        RendererTexture* Fallback = GlobalRenderer.WhiteTexture;
        VkWriteDescriptorSet Writes[1];
        VkDescriptorImageInfo ImageInfos[1];
        F32 Push[8];
        VkDeviceSize Offset = 0;
        U32 Slot = Output->FrameIndex;
        U32 I;

        if (Output->UiBatchCount == 0)
        {
                return true;
        }
        if (Output->UiVertexCount > Output->UiVertexCapacityOnDevice[Slot]
                || Output->UiIndexCount > Output->UiIndexCapacityOnDevice[Slot])
        {
                U32 VertexCapacity = Output->UiVertexCapacityOnDevice[Slot] ? Output->UiVertexCapacityOnDevice[Slot] : RENDERER_UI_INITIAL_VERTICES;
                U32 IndexCapacity = Output->UiIndexCapacityOnDevice[Slot] ? Output->UiIndexCapacityOnDevice[Slot] : RENDERER_UI_INITIAL_INDICES;

                while (VertexCapacity < Output->UiVertexCount)
                {
                        VertexCapacity *= 2;
                }
                while (IndexCapacity < Output->UiIndexCount)
                {
                        IndexCapacity *= 2;
                }
                if (!RendererFrame_GrowUiBuffers(Output, Slot, VertexCapacity, IndexCapacity))
                {
                        return false; // the overlay is skipped, the frame itself stays valid
                }
        }
        if (Output->UiVertexBuffers[Slot].Mapped == NULL || Output->UiIndexBuffers[Slot].Mapped == NULL)
        {
                return false;
        }
        memcpy(Output->UiVertexBuffers[Slot].Mapped, Output->UiVertices, (USize)Output->UiVertexCount * sizeof(RendererUiVertex));
        memcpy(Output->UiIndexBuffers[Slot].Mapped, Output->UiIndices, (USize)Output->UiIndexCount * sizeof(U32));

        // the push block of the Ui shader: pixel -> NDC (Vulkan y down,
        // row 0 maps to -1, the top of the screen), then the clip rect in
        // fragment coordinates (top-left origin, same as the Ui geometry)
        memset(Push, 0, sizeof(Push));
        Push[0] = 2.0f / (F32)Output->Width;
        Push[1] = 2.0f / (F32)Output->Height;
        Push[2] = -1.0f;
        Push[3] = -1.0f;
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->UiPipeline);
        Vk.CmdBindVertexBuffers(Command, 0, 1, &Output->UiVertexBuffers[Slot].Buffer, &Offset);
        Vk.CmdBindIndexBuffer(Command, Output->UiIndexBuffers[Slot].Buffer, 0, VK_INDEX_TYPE_UINT32);
        memset(Writes, 0, sizeof(Writes));
        memset(ImageInfos, 0, sizeof(ImageInfos));
        Writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        Writes[0].dstBinding = 0;
        Writes[0].descriptorCount = 1;
        Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        Writes[0].pImageInfo = ImageInfos;
        ImageInfos[0].sampler = Output->LinearSampler;
        ImageInfos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        for (I = 0; I < Output->UiBatchCount; ++I)
        {
                RendererUiBatch* Batch = &Output->UiBatches[I];
                RendererTexture* Texture = Batch->Texture ? Batch->Texture : Fallback;

                // the rect shares the fragment origin: no flip needed
                Push[4] = (F32)Batch->Clip.X;
                Push[5] = (F32)Batch->Clip.Y;
                Push[6] = (F32)(Batch->Clip.X + Batch->Clip.Width);
                Push[7] = (F32)(Batch->Clip.Y + Batch->Clip.Height);
                ImageInfos[0].imageView = Texture->Image.View;
                Writes[0].dstSet = Output->UiSets[Slot][I];
                Vk.UpdateDescriptorSets(GlobalRenderer.Device, 1, Writes, 0, NULL);
                Vk.CmdPushConstants(Command, Output->UiPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(F32) * 8, Push);
                Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->UiPipelineLayout, 0, 1, &Output->UiSets[Slot][I], 0, NULL);
                Vk.CmdDrawIndexed(Command, Batch->IndexCount, 1, Batch->IndexOffset, (I32)Batch->VertexOffset, 0);
        }
        return true;
}

Bool RendererFrame_RecordComposition(RendererOutput* Output)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        VkCommandBuffer Command = Frame->CompositionCommand;
        VkCommandBufferBeginInfo BeginInfo;
        VkImageMemoryBarrier2 ImageBarriers[1];
        VkDependencyInfo Dependency;
        VkRenderingAttachmentInfo ColorAttachments[1];
        VkRenderingInfo RenderingInfo;
        VkViewport Viewport;
        VkRect2D Scissor;
        VkClearValue ClearValue;

        Vk.ResetCommandBuffer(Command, 0);
        memset(&BeginInfo, 0, sizeof(BeginInfo));
        BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (Vk.BeginCommandBuffer(Command, &BeginInfo) != VK_SUCCESS)
        {
                return false;
        }

        // (9) transition the swapchain image into its write layout, next to
        // the only pass that touches it (src none, contents discarded): the
        // acquire semaphore wait of this submission orders it.
        memset(ImageBarriers, 0, sizeof(ImageBarriers));
        ImageBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        ImageBarriers[0].dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        ImageBarriers[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ImageBarriers[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ImageBarriers[0].image = Output->SwapchainImages[Output->ImageIndex];
        ImageBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[0].subresourceRange.levelCount = 1;
        ImageBarriers[0].subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);

        // Composition start, written at the color attachment stage: the
        // acquire semaphore wait of this batch blocks exactly that stage, so
        // the query fires once the image is available and the pass duration
        // (query 4 to 5) excludes the swapchain wait.
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 4);
        }

        // (10) composition: fullscreen triangle tone-mapped into the swapchain
        ClearValue.color.float32[0] = 0.0f;
        ClearValue.color.float32[1] = 0.0f;
        ClearValue.color.float32[2] = 0.0f;
        ClearValue.color.float32[3] = 0.0f;
        memset(&ColorAttachments[0], 0, sizeof(ColorAttachments[0]));
        ColorAttachments[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ColorAttachments[0].imageView = Output->SwapchainViews[Output->ImageIndex];
        ColorAttachments[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ColorAttachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ColorAttachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ColorAttachments[0].clearValue = ClearValue;
        memset(&RenderingInfo, 0, sizeof(RenderingInfo));
        RenderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        RenderingInfo.renderArea.extent.width = Output->Width;
        RenderingInfo.renderArea.extent.height = Output->Height;
        RenderingInfo.layerCount = 1;
        RenderingInfo.colorAttachmentCount = 1;
        RenderingInfo.pColorAttachments = ColorAttachments;
        Vk.CmdBeginRendering(Command, &RenderingInfo);
        Viewport.x = 0.0f;
        Viewport.y = 0.0f;
        Viewport.width = (F32)Output->Width;
        Viewport.height = (F32)Output->Height;
        Viewport.minDepth = 0.0f;
        Viewport.maxDepth = 1.0f;
        Scissor.offset.x = 0;
        Scissor.offset.y = 0;
        Scissor.extent.width = Output->Width;
        Scissor.extent.height = Output->Height;
        Vk.CmdSetViewport(Command, 0, 1, &Viewport);
        Vk.CmdSetScissor(Command, 0, 1, &Scissor);
        Vk.CmdBindPipeline(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->CompositionPipeline);
        Vk.CmdBindDescriptorSets(Command, VK_PIPELINE_BIND_POINT_GRAPHICS, Output->CompositionPipelineLayout, 0, 1, &Output->CompositionSet, 0, NULL);
        Vk.CmdDraw(Command, 3, 1, 0, 0);
        RendererFrame_RecordUi(Output, Command); // a recording failure skips the overlay, the frame stays valid
        Vk.CmdEndRendering(Command);
        if (Output->TimestampPool != VK_NULL_HANDLE)
        {
                Vk.CmdWriteTimestamp2(Command, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, Output->TimestampPool,
                        Output->FrameIndex * RENDERER_TIMESTAMP_QUERIES + 5);
        }

        // (11) hand the swapchain image to the presentation engine
        memset(ImageBarriers, 0, sizeof(ImageBarriers));
        ImageBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ImageBarriers[0].srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        ImageBarriers[0].srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        ImageBarriers[0].dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
        ImageBarriers[0].dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;
        ImageBarriers[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ImageBarriers[0].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        ImageBarriers[0].image = Output->SwapchainImages[Output->ImageIndex];
        ImageBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ImageBarriers[0].subresourceRange.levelCount = 1;
        ImageBarriers[0].subresourceRange.layerCount = 1;
        memset(&Dependency, 0, sizeof(Dependency));
        Dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        Dependency.imageMemoryBarrierCount = 1;
        Dependency.pImageMemoryBarriers = ImageBarriers;
        Vk.CmdPipelineBarrier2(Command, &Dependency);

        return Vk.EndCommandBuffer(Command) == VK_SUCCESS;
}

// Submit and present

Bool RendererFrame_Submit(RendererOutput* Output)
{
        RendererFrame* Frame = &Output->Frames[Output->FrameIndex];
        VkSemaphore RenderSemaphore = Output->RenderSemaphores[Output->ImageIndex];
        VkPipelineStageFlags WaitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo Submits[2];
        VkPresentInfoKHR PresentInfo;
        VkResult Result;

        // Two batches in one submission: the G-buffer, binning and lighting
        // run without any wait, and only the composition batch waits on the
        // acquire at the color attachment stage - a late image availability
        // stalls the tone map alone, not the G-buffer pass.
        memset(&Submits[0], 0, sizeof(Submits[0]));
        Submits[0].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        Submits[0].commandBufferCount = 1;
        Submits[0].pCommandBuffers = &Frame->Command;
        memset(&Submits[1], 0, sizeof(Submits[1]));
        Submits[1].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        Submits[1].waitSemaphoreCount = 1;
        Submits[1].pWaitSemaphores = &Frame->AcquireSemaphore;
        Submits[1].pWaitDstStageMask = &WaitStage;
        Submits[1].commandBufferCount = 1;
        Submits[1].pCommandBuffers = &Frame->CompositionCommand;
        Submits[1].signalSemaphoreCount = 1;
        Submits[1].pSignalSemaphores = &RenderSemaphore;
        if (Vk.QueueSubmit(GlobalRenderer.Queue, 2, Submits, Frame->Fence) != VK_SUCCESS)
        {
                RendererFrame_SignalFence(Frame, true); // keep the fence invariant
                return false;
        }
        Frame->TimestampsWritten = true; // this submission resets and writes the slot's queries
        Output->SubmissionSerial += 1;

        memset(&PresentInfo, 0, sizeof(PresentInfo));
        PresentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        PresentInfo.waitSemaphoreCount = 1;
        PresentInfo.pWaitSemaphores = &RenderSemaphore;
        PresentInfo.swapchainCount = 1;
        PresentInfo.pSwapchains = &Output->Swapchain;
        PresentInfo.pImageIndices = &Output->ImageIndex;
        Result = Vk.QueuePresentKHR(GlobalRenderer.Queue, &PresentInfo);
        if (Result == VK_SUCCESS)
        {
                RendererMemory_FlushDeferred(); // some queued mesh deletions may have retired now
                return true;
        }
        if (Result == VK_SUBOPTIMAL_KHR || Result == VK_ERROR_OUT_OF_DATE_KHR)
        {
                Output->Recreate = true;
                RendererMemory_FlushDeferred();
                return true;
        }
        RendererMemory_FlushDeferred();
        return false;
}
