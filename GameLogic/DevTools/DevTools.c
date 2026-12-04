/*
        DevTools.c - the in-game developer tools (see DevTools.h).
*/

#include "DevTools.h"

#if DEVTOOLS_COMPILED

#include "../Kernel/IO/IO.h"
#include "../Kernel/Gi/Gi.h"

#include <stdio.h>
#include <string.h>

enum
{
        DevToolsKeyToggle = 0x70, // F1
        DevToolsKeyVsync = 0x56, // V
        DevToolsKeyAntiAliasing = 0x54, // T
        DevToolsKeyShadows = 0x53, // S
        DevToolsKeyLocalShadows = 0x4C, // L
        DevToolsKeyGi = 0x47 // G
};

typedef struct DevToolsState
{
        Bool Active;
        Bool Vsync; // the launcher creates outputs with vsync on
        Bool AntiAliasing; // the launcher creates outputs with TAA on
        Bool Shadows; // the launcher creates outputs with the sun cascades on
        Bool LocalShadows; // ... and with the PhosphorShadows pages on
        Bool Gi; // the PhosphorGI probe update, on by default
        F32 StatsSeconds;
} DevToolsState;

static DevToolsState GlobalDevTools;

Bool DevTools_IsCompiled()
{
        return true;
}

Bool DevTools_IsActive()
{
        return GlobalDevTools.Active;
}

void DevTools_Reset()
{
        memset(&GlobalDevTools, 0, sizeof(GlobalDevTools));
        GlobalDevTools.Vsync = true;
        GlobalDevTools.AntiAliasing = true;
        GlobalDevTools.Shadows = true;
        GlobalDevTools.LocalShadows = true;
        GlobalDevTools.Gi = true;
}

void DevTools_Update(const DevToolsFrame* Frame)
{
        RendererStats Stats;

        if (Frame == NULL || Frame->Output == NULL || Frame->Player == NULL)
        {
                return;
        }

        if (Io_IsKeyPressed(DevToolsKeyToggle))
        {
                GlobalDevTools.Active = !GlobalDevTools.Active;
                printf("dev tools %s\n", GlobalDevTools.Active ? "on (F1 toggles, V vsync, T taa, S sun shadows, L local shadows, G gi)" : "off");
        }
        if (!GlobalDevTools.Active)
        {
                return;
        }

        if (Io_IsKeyPressed(DevToolsKeyVsync))
        {
                GlobalDevTools.Vsync = !GlobalDevTools.Vsync;
                RendererOutput_SetVsync(Frame->Output, GlobalDevTools.Vsync);
                printf("vsync %s\n", GlobalDevTools.Vsync ? "on (FIFO)" : "off (mailbox / immediate)");
        }
        if (Io_IsKeyPressed(DevToolsKeyAntiAliasing))
        {
                GlobalDevTools.AntiAliasing = !GlobalDevTools.AntiAliasing;
                RendererOutput_SetAntiAliasing(Frame->Output, GlobalDevTools.AntiAliasing);
                printf("temporal antialiasing %s\n", GlobalDevTools.AntiAliasing ? "on (jitter + history resolve)" : "off (the resolve copies)");
        }
        if (Io_IsKeyPressed(DevToolsKeyShadows))
        {
                GlobalDevTools.Shadows = !GlobalDevTools.Shadows;
                RendererOutput_SetShadows(Frame->Output, GlobalDevTools.Shadows);
                printf("sun shadow cascades %s\n", GlobalDevTools.Shadows ? "on (4 cascades, pcf)" : "off");
        }
        if (Io_IsKeyPressed(DevToolsKeyLocalShadows))
        {
                GlobalDevTools.LocalShadows = !GlobalDevTools.LocalShadows;
                RendererOutput_SetLocalShadows(Frame->Output, GlobalDevTools.LocalShadows);
                printf("local light shadows %s\n", GlobalDevTools.LocalShadows ? "on (ranked pages, staggered pcf)" : "off");
        }
        if (Io_IsKeyPressed(DevToolsKeyGi))
        {
                GlobalDevTools.Gi = !GlobalDevTools.Gi;
                Gi_SetActive(GlobalDevTools.Gi);
                printf("phosphorgi %s\n", GlobalDevTools.Gi ? "on (probe clipmap, emissive + bounced light)" : "off (the flat ambient)");
        }

        GlobalDevTools.StatsSeconds += Frame->DeltaSeconds;
        if (GlobalDevTools.StatsSeconds >= 1.0f)
        {
                GlobalDevTools.StatsSeconds = 0.0f;
                if (RendererOutput_GetStats(Frame->Output, &Stats))
                {
                        const Player* P = Frame->Player;

                        {
                                GiStats Gi;

                                Gi_GetStats(&Gi); // the GI foundation: the pending slab work of the clip ladder
                                printf("frame %llu: cpu %.2f ms (avg %.2f, fence wait %.2f, acquire wait %.2f), gpu %.2f ms (avg %.2f): shadows %.2f, gbuffer %.2f, binning %.2f, lighting %.2f, forward %.2f, gi %.2f, taa %.2f, composition %.2f; pos %.1f %.1f %.1f, yaw %.0f deg, pitch %.0f deg, speed %.1f; %u draws, %u culled, %u lights, %u local shadow pages (%u refreshed), %u clusters %ux%u; gi %u refills, %u invalidations%s\n",
                                        (unsigned long long)Stats.FrameCount, Stats.LastCpuFrameMs, Stats.SmoothedCpuFrameMs,
                                        Stats.LastCpuFenceWaitMs, Stats.LastCpuAcquireWaitMs,
                                        Stats.LastGpuFrameMs, Stats.SmoothedGpuFrameMs, Stats.GpuShadowsMs, Stats.GpuGBufferMs, Stats.GpuBinningMs,
                                        Stats.GpuLightingMs, Stats.GpuForwardMs, Stats.GpuGiMs, Stats.GpuTaaMs, Stats.GpuCompositionMs,
                                        P->Position[0], P->Position[1], P->Position[2],
                                        P->Yaw * 57.2957795f, P->Pitch * 57.2957795f, P->Speed,
                                        Stats.DrawCalls, Stats.CulledDraws, Stats.LightCount, Stats.LocalShadowPages, Stats.LocalShadowRefreshes, Stats.ClusterCount, Stats.Width, Stats.Height,
                                        Gi.PendingRefills, Gi.PendingInvalidations, Gi.FullyInvalidated ? ", full invalidation pending" : "");
                        }
                }
        }
}

#else

Bool DevTools_IsCompiled()
{
        return false;
}

Bool DevTools_IsActive()
{
        return false;
}

void DevTools_Reset()
{
}

void DevTools_Update(const DevToolsFrame* Frame)
{
        (void)Frame;
}

#endif
