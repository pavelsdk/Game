/*
        DevTools.c - the in-game developer tools (see DevTools.h).
*/

#include "DevTools.h"

#if DEVTOOLS_COMPILED

#include "../Kernel/IO/IO.h"

#include <stdio.h>
#include <string.h>

enum
{
        DevToolsKeyToggle = 0x70, // F1
        DevToolsKeyVsync = 0x56, // V
        DevToolsKeyAntiAliasing = 0x54 // T
};

typedef struct DevToolsState
{
        Bool Active;
        Bool Vsync; // the launcher creates outputs with vsync on
        Bool AntiAliasing; // the launcher creates outputs with TAA on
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
                printf("dev tools %s\n", GlobalDevTools.Active ? "on (F1 toggles, V vsync, T taa)" : "off");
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

        GlobalDevTools.StatsSeconds += Frame->DeltaSeconds;
        if (GlobalDevTools.StatsSeconds >= 1.0f)
        {
                GlobalDevTools.StatsSeconds = 0.0f;
                if (RendererOutput_GetStats(Frame->Output, &Stats))
                {
                        const Player* P = Frame->Player;

                        printf("frame %llu: cpu %.2f ms (avg %.2f, fence wait %.2f, acquire wait %.2f), gpu %.2f ms (avg %.2f): gbuffer %.2f, binning %.2f, lighting %.2f, taa %.2f, composition %.2f; pos %.1f %.1f %.1f, yaw %.0f deg, pitch %.0f deg, speed %.1f; %u draws, %u lights, %u clusters %ux%u\n",
                                (unsigned long long)Stats.FrameCount, Stats.LastCpuFrameMs, Stats.SmoothedCpuFrameMs,
                                Stats.LastCpuFenceWaitMs, Stats.LastCpuAcquireWaitMs,
                                Stats.LastGpuFrameMs, Stats.SmoothedGpuFrameMs, Stats.GpuGBufferMs, Stats.GpuBinningMs,
                                Stats.GpuLightingMs, Stats.GpuTaaMs, Stats.GpuCompositionMs,
                                P->Position[0], P->Position[1], P->Position[2],
                                P->Yaw * 57.2957795f, P->Pitch * 57.2957795f, P->Speed,
                                Stats.DrawCalls, Stats.LightCount, Stats.ClusterCount, Stats.Width, Stats.Height);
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
