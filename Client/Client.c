#include "../Kernel/Kernel.h"
#include "../Kernel/Memory/Memory.h"
#include "../Kernel/Shaders/Shaders.h"
#include "../Kernel/UI/UI.h"
#include "../Kernel/FileSystem/FileSystem.h"
#include "../Kernel/Renderer/Renderer.h"
#include "../Kernel/Logging/Crash.h"

#include <stdio.h>
#include <string.h>
#include <math.h>

// One axis-aligned model matrix: uniform scale then translate (column major).

static void ClientModel(F32 Out[16], F32 X, F32 Y, F32 Z, F32 Scale)
{
        memset(Out, 0, 16 * sizeof(F32));
        Out[0] = Scale;
        Out[5] = Scale;
        Out[10] = Scale;
        Out[12] = X;
        Out[13] = Y;
        Out[14] = Z;
        Out[15] = 1.0f;
}

// Cube with per-face normals, counter-clockwise seen from outside.

static const RendererVertex CubeVertices[24] =
{
        { { -0.5f, -0.5f, 0.5f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f } },
        { { 0.5f, -0.5f, 0.5f }, { 0.0f, 0.0f, 1.0f }, { 1.0f, 0.0f } },
        { { 0.5f, 0.5f, 0.5f }, { 0.0f, 0.0f, 1.0f }, { 1.0f, 1.0f } },
        { { -0.5f, 0.5f, 0.5f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f } },

        { { 0.5f, -0.5f, -0.5f }, { 0.0f, 0.0f, -1.0f }, { 0.0f, 0.0f } },
        { { -0.5f, -0.5f, -0.5f }, { 0.0f, 0.0f, -1.0f }, { 1.0f, 0.0f } },
        { { -0.5f, 0.5f, -0.5f }, { 0.0f, 0.0f, -1.0f }, { 1.0f, 1.0f } },
        { { 0.5f, 0.5f, -0.5f }, { 0.0f, 0.0f, -1.0f }, { 0.0f, 1.0f } },

        { { 0.5f, -0.5f, 0.5f }, { 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f } },
        { { 0.5f, -0.5f, -0.5f }, { 1.0f, 0.0f, 0.0f }, { 1.0f, 0.0f } },
        { { 0.5f, 0.5f, -0.5f }, { 1.0f, 0.0f, 0.0f }, { 1.0f, 1.0f } },
        { { 0.5f, 0.5f, 0.5f }, { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f } },

        { { -0.5f, -0.5f, -0.5f }, { -1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f } },
        { { -0.5f, -0.5f, 0.5f }, { -1.0f, 0.0f, 0.0f }, { 1.0f, 0.0f } },
        { { -0.5f, 0.5f, 0.5f }, { -1.0f, 0.0f, 0.0f }, { 1.0f, 1.0f } },
        { { -0.5f, 0.5f, -0.5f }, { -1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f } },

        { { -0.5f, 0.5f, 0.5f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f } },
        { { 0.5f, 0.5f, 0.5f }, { 0.0f, 1.0f, 0.0f }, { 1.0f, 0.0f } },
        { { 0.5f, 0.5f, -0.5f }, { 0.0f, 1.0f, 0.0f }, { 1.0f, 1.0f } },
        { { -0.5f, 0.5f, -0.5f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 1.0f } },

        { { -0.5f, -0.5f, -0.5f }, { 0.0f, -1.0f, 0.0f }, { 0.0f, 0.0f } },
        { { 0.5f, -0.5f, -0.5f }, { 0.0f, -1.0f, 0.0f }, { 1.0f, 0.0f } },
        { { 0.5f, -0.5f, 0.5f }, { 0.0f, -1.0f, 0.0f }, { 1.0f, 1.0f } },
        { { -0.5f, -0.5f, 0.5f }, { 0.0f, -1.0f, 0.0f }, { 0.0f, 1.0f } },
};

static const U32 CubeIndices[36] =
{
        0, 1, 2, 0, 2, 3,
        4, 5, 6, 4, 6, 7,
        8, 9, 10, 8, 10, 11,
        12, 13, 14, 12, 14, 15,
        16, 17, 18, 16, 18, 19,
        20, 21, 22, 20, 22, 23
};

#define CLIENT_LIGHT_COUNT 48

// Reverse of the startup ladder from whatever stage was reached; the
// destroys are NULL-safe, so a failed stage just falls through.
static void ClientShutdown(RendererMesh* Floor, RendererMesh* Column, UiWindow* Window, RendererOutput* Output)
{
        RendererOutput_Destroy(Output);
        RendererMesh_Destroy(Column);
        RendererMesh_Destroy(Floor);
        UiWindow_Destroy(Window);
        Renderer_Shutdown();
        Ui_Shutdown();
        Shaders_Shutdown();
        Crash_Shutdown();
        FileSystem_Shutdown();
        Memory_Shutdown();
}

int main()
{
        MemoryInitParams MemoryParams;
        UiParams UiArguments;
        FileSystemParams FileSystemArguments;
        RendererParams RendererArguments;
        UiWindowParams WindowParams;
        RendererMeshParams MeshParams;
        RendererOutputParams OutputParams;
        RendererCamera Camera;
        RendererEnvironment Environment;
        RendererLight Lights[CLIENT_LIGHT_COUNT];
        RendererAdapter Adapter;
        CrashParams CrashArguments;
        RendererStats Stats;
        RendererOutput* Output;
        RendererMesh* Floor;
        RendererMesh* Column;
        UiWindow* Window;
        F32 Model[16];
        U32 Frame = 0;
        U32 I;
        Bool Running = true;
        Bool Vsync = true;
        Bool VKeyDown = false;

        printf("kernel version is %s\n", Kernel_GetVersion());

        memset(&MemoryParams, 0, sizeof(MemoryParams));
        if (!Memory_Initialize(&MemoryParams))
        {
                printf("memory module failed to initialize\n");
                return 1;
        }
        memset(&CrashArguments, 0, sizeof(CrashArguments));
        if (!Crash_Initialize(&CrashArguments))
        {
                printf("crash module failed to initialize\n");
                ClientShutdown(NULL, NULL, NULL, NULL);
                return 1;
        }
        Crash_Mark("engine startup");
        // Crash_Test(); // uncomment to verify the crash handler end to end
        if (!Shaders_Initialize())
        {
                printf("shaders module failed to initialize: %s\n", Shaders_GetLastError());
                ClientShutdown(NULL, NULL, NULL, NULL);
                return 1;
        }
        Crash_Mark("shaders module initialized");
        memset(&FileSystemArguments, 0, sizeof(FileSystemArguments));
        if (!FileSystem_Initialize(&FileSystemArguments))
        {
                printf("file system module failed to initialize\n");
                ClientShutdown(NULL, NULL, NULL, NULL);
                return 1;
        }
        Crash_Mark("file system module initialized");
        memset(&UiArguments, 0, sizeof(UiArguments));
        if (!Ui_Initialize(&UiArguments))
        {
                printf("ui module failed to initialize\n");
                ClientShutdown(NULL, NULL, NULL, NULL);
                return 1;
        }
        Crash_Mark("ui module initialized");
        memset(&RendererArguments, 0, sizeof(RendererArguments));
        RendererArguments.Debug = true;
        if (!Renderer_Initialize(&RendererArguments))
        {
                printf("renderer module failed to initialize: %s\n", Renderer_GetLastError());
                ClientShutdown(NULL, NULL, NULL, NULL);
                return 1;
        }
        memset(&Adapter, 0, sizeof(Adapter));
        Renderer_GetAdapter(&Adapter);
        printf("renderer adapter: %s\n", Adapter.Name);
        Crash_Mark("renderer module initialized");

        memset(&WindowParams, 0, sizeof(WindowParams));
        WindowParams.Title = "Phosphor - Clustered Deferred Renderer";
        WindowParams.Width = 1600; // windowed restore size, fullscreen overrides it
        WindowParams.Height = 900;
        WindowParams.Monitor = -1; // monitor the window is on
        WindowParams.Flags = UiWindowFlagFullscreen;
        Window = UiWindow_Create(&WindowParams);
        if (Window == NULL)
        {
                printf("window creation failed\n");
                ClientShutdown(NULL, NULL, NULL, NULL);
                return 1;
        }
        Crash_Mark("window created");

        memset(&MeshParams, 0, sizeof(MeshParams));
        MeshParams.Vertices = CubeVertices;
        MeshParams.VertexCount = 24;
        MeshParams.Indices = CubeIndices;
        MeshParams.IndexCount = 36;
        MeshParams.BaseColor[0] = 0.55f;
        MeshParams.BaseColor[1] = 0.55f;
        MeshParams.BaseColor[2] = 0.58f;
        MeshParams.Roughness = 0.9f;
        Floor = RendererMesh_Create(&MeshParams);
        MeshParams.BaseColor[0] = 0.85f;
        MeshParams.BaseColor[1] = 0.85f;
        MeshParams.BaseColor[2] = 0.9f;
        MeshParams.Roughness = 0.35f;
        MeshParams.Metallic = 0.1f;
        MeshParams.Flags = ShaderFlagAlphaTest; // routes the columns through the compiled ALPHA_TEST variant
        MeshParams.Alpha = 0.75f;
        Column = RendererMesh_Create(&MeshParams);
        if (Floor == NULL || Column == NULL)
        {
                printf("mesh upload failed\n");
                ClientShutdown(Floor, Column, Window, NULL);
                return 1;
        }
        Crash_Mark("meshes uploaded");

        memset(&OutputParams, 0, sizeof(OutputParams));
        OutputParams.Window = Window;
        OutputParams.FramesInFlight = 2;
        OutputParams.Vsync = true;
        Output = RendererOutput_Create(&OutputParams);
        if (Output == NULL)
        {
                printf("renderer output creation failed\n");
                ClientShutdown(Floor, Column, Window, NULL);
                return 1;
        }
        Crash_Mark("renderer output created");

        for (I = 0; I < CLIENT_LIGHT_COUNT; ++I)
        {
                F32 Hue = (F32)I / (F32)CLIENT_LIGHT_COUNT;
                F32 Angle = Hue * 6.2831853f;

                Lights[I].Color[0] = 0.5f + 0.5f * sinf(Angle);
                Lights[I].Color[1] = 0.5f + 0.5f * sinf(Angle + 2.0943951f);
                Lights[I].Color[2] = 0.5f + 0.5f * sinf(Angle + 4.1887902f);
                Lights[I].Intensity = 25.0f;
                Lights[I].Radius = 4.0f;
        }

        while (Running)
        {
                F32 Orbit;
                C8 Mark[32];
                Bool VKeyNow;

                Ui_PollEvents();
                if (UiWindow_ShouldClose(Window) || Ui_ShouldQuit() || Ui_IsKeyDown(0x1B)) // ESC
                {
                        Running = false;
                }

                // V toggles vsync at runtime (edge detected against autorepeat)
                VKeyNow = Ui_IsKeyDown(0x56);
                if (VKeyNow && !VKeyDown)
                {
                        Vsync = !Vsync;
                        RendererOutput_SetVsync(Output, Vsync);
                        printf("vsync %s\n", Vsync ? "on (FIFO)" : "off (mailbox / immediate)");
                }
                VKeyDown = VKeyNow;

                Orbit = (F32)Frame * 0.004f;
                Camera.Position[0] = sinf(Orbit) * 14.0f;
                Camera.Position[1] = 7.0f;
                Camera.Position[2] = cosf(Orbit) * 14.0f;
                Camera.Target[0] = 0.0f;
                Camera.Target[1] = 1.0f;
                Camera.Target[2] = 0.0f;
                Camera.FovYRadians = 1.04719755f;
                Camera.NearZ = 0.1f;
                Camera.FarZ = 120.0f;

                Environment.SunDirection[0] = 0.4f;
                Environment.SunDirection[1] = -0.8f;
                Environment.SunDirection[2] = 0.3f;
                Environment.SunColor[0] = 0.25f;
                Environment.SunColor[1] = 0.23f;
                Environment.SunColor[2] = 0.2f;
                Environment.AmbientColor[0] = 0.03f;
                Environment.AmbientColor[1] = 0.03f;
                Environment.AmbientColor[2] = 0.04f;
                Environment.Exposure = 1.1f;

                for (I = 0; I < CLIENT_LIGHT_COUNT; ++I)
                {
                        F32 Angle = Orbit * 0.5f + (F32)I / (F32)CLIENT_LIGHT_COUNT * 6.2831853f;

                        Lights[I].Position[0] = sinf(Angle) * 9.0f;
                        Lights[I].Position[1] = 1.5f + 0.5f * sinf(Angle * 3.0f);
                        Lights[I].Position[2] = cosf(Angle) * 9.0f;
                }

                if (RendererOutput_BeginFrame(Output, &Camera, &Environment, Lights, CLIENT_LIGHT_COUNT))
                {
                        ClientModel(Model, 0.0f, -0.5f, 0.0f, 1.0f);
                        Model[0] = 20.0f; // ground slab: 20 x 0.08 x 20, normals stay axis aligned
                        Model[5] = 0.04f;
                        Model[10] = 20.0f;
                        RendererOutput_DrawMesh(Output, Floor, Model);
                        for (I = 0; I < 8; ++I)
                        {
                                F32 Angle = (F32)I / 8.0f * 6.2831853f;

                                ClientModel(Model, sinf(Angle) * 6.0f, 1.0f, cosf(Angle) * 6.0f, 0.5f);
                                RendererOutput_DrawMesh(Output, Column, Model);
                        }
                        if (!RendererOutput_EndFrame(Output))
                        {
                                Running = false;
                        }
                }

                if ((Frame % 120) == 0 && RendererOutput_GetStats(Output, &Stats))
                {
                        printf("frame %llu: cpu %.2f ms (avg %.2f, fence wait %.2f, acquire wait %.2f), gpu %.2f ms (avg %.2f): gbuffer %.2f, binning %.2f, lighting %.2f, composition %.2f; %u draws, %u lights, %u clusters %ux%u\n",
                                (unsigned long long)Stats.FrameCount, Stats.LastCpuFrameMs, Stats.SmoothedCpuFrameMs,
                                Stats.LastCpuFenceWaitMs, Stats.LastCpuAcquireWaitMs,
                                Stats.LastGpuFrameMs, Stats.SmoothedGpuFrameMs, Stats.GpuGBufferMs, Stats.GpuBinningMs,
                                Stats.GpuLightingMs, Stats.GpuCompositionMs, Stats.DrawCalls,
                                Stats.LightCount, Stats.ClusterCount, Stats.Width, Stats.Height);
                }
                if ((Frame % 300) == 0)
                {
                        snprintf(Mark, sizeof(Mark), "frame %llu", (unsigned long long)Frame);
                        Crash_Mark(Mark);
                }
                ++Frame;
        }

        Crash_Mark("engine shutdown");
        ClientShutdown(Floor, Column, Window, Output);
        return 0;
}
