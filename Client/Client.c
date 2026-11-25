#include "../Kernel/Kernel.h"
#include "../Kernel/Memory/Memory.h"
#include "../Kernel/Shaders/Shaders.h"
#include "../Kernel/UI/UI.h"
#include "../Kernel/Renderer/Renderer.h"
#include "../Kernel/Logging/Crash.h"

#include <windows.h> // QueryPerformanceCounter / LARGE_INTEGER of ClientSeconds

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

// Seconds on the high resolution clock.

static F64 ClientSeconds()
{
        LARGE_INTEGER Frequency;
        LARGE_INTEGER Counter;

        QueryPerformanceFrequency(&Frequency);
        QueryPerformanceCounter(&Counter);
        return (F64)Counter.QuadPart / (F64)Frequency.QuadPart;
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

// Everything one frame touches, shared with the modal move / size callback
// (the main loop is blocked inside Ui_PollEvents while that runs).

typedef struct ClientState
{
        UiWindow* Window;
        RendererOutput* Output;
        RendererMesh* Floor;
        RendererMesh* Column;
        RendererLight Lights[CLIENT_LIGHT_COUNT];
        RendererStats Stats;
        F64 LastSeconds; // 0 until the first frame
        F32 Orbit; // accumulated orbit angle, radians
        U64 Frame;
        Bool Running;
        Bool Vsync;
        Bool VKeyDown;
} ClientState;

/* One frame: input, animation, camera, draw and stats. PollEvents is false
* when the modal move / size callback runs the frame (the modal loop owns the
* message pump for the duration). */

static void ClientFrame(ClientState* State, Bool PollEvents)
{
        RendererCamera Camera;
        RendererEnvironment Environment;
        F32 Model[16];
        C8 Mark[32];
        Bool VKeyNow;
        F64 Now;
        F32 Delta;
        U32 I;

        if (PollEvents)
        {
                Ui_PollEvents();
        }
        if (UiWindow_ShouldClose(State->Window) || Ui_ShouldQuit() || Ui_IsKeyDown(0x1B)) // ESC
        {
                State->Running = false;
        }

        // V toggles vsync at runtime (edge detected against autorepeat)
        VKeyNow = Ui_IsKeyDown(0x56);
        if (VKeyNow && !State->VKeyDown)
        {
                State->Vsync = !State->Vsync;
                RendererOutput_SetVsync(State->Output, State->Vsync);
                printf("vsync %s\n", State->Vsync ? "on (FIFO)" : "off (mailbox / immediate)");
        }
        State->VKeyDown = VKeyNow;

        // The orbit advances with real time (the old Frame * 0.004 was
        // calibrated to 60 fps and changed speed with the frame rate).
        Now = ClientSeconds();
        Delta = State->LastSeconds > 0.0 ? (F32)(Now - State->LastSeconds) : 0.0f;
        if (Delta > 0.1f || Delta < 0.0f)
        {
                Delta = 0.1f; // a modal drag, a debug break or a lost clock must not jump the orbit
        }
        State->LastSeconds = Now;
        State->Orbit += Delta * 0.24f; // ~0.004 rad per 60 fps frame

        Camera.Position[0] = sinf(State->Orbit) * 14.0f;
        Camera.Position[1] = 7.0f;
        Camera.Position[2] = cosf(State->Orbit) * 14.0f;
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
                F32 Angle = State->Orbit * 0.5f + (F32)I / (F32)CLIENT_LIGHT_COUNT * 6.2831853f;

                State->Lights[I].Position[0] = sinf(Angle) * 9.0f;
                State->Lights[I].Position[1] = 1.5f + 0.5f * sinf(Angle * 3.0f);
                State->Lights[I].Position[2] = cosf(Angle) * 9.0f;
        }

        if (RendererOutput_BeginFrame(State->Output, &Camera, &Environment, State->Lights, CLIENT_LIGHT_COUNT))
        {
                ClientModel(Model, 0.0f, -0.5f, 0.0f, 1.0f);
                Model[0] = 20.0f; // ground slab: 20 x 0.08 x 20, normals stay axis aligned
                Model[5] = 0.04f;
                Model[10] = 20.0f;
                RendererOutput_DrawMesh(State->Output, State->Floor, Model);
                for (I = 0; I < 8; ++I)
                {
                        F32 Angle = (F32)I / 8.0f * 6.2831853f;

                        ClientModel(Model, sinf(Angle) * 6.0f, 1.0f, cosf(Angle) * 6.0f, 0.5f);
                        RendererOutput_DrawMesh(State->Output, State->Column, Model);
                }
                if (!RendererOutput_EndFrame(State->Output))
                {
                        State->Running = false;
                }
        }

        if ((State->Frame % 120) == 0 && RendererOutput_GetStats(State->Output, &State->Stats))
        {
                printf("frame %llu: cpu %.2f ms (avg %.2f, fence wait %.2f, acquire wait %.2f), gpu %.2f ms (avg %.2f): gbuffer %.2f, binning %.2f, lighting %.2f, composition %.2f; %u draws, %u lights, %u clusters %ux%u\n",
                        (unsigned long long)State->Stats.FrameCount, State->Stats.LastCpuFrameMs, State->Stats.SmoothedCpuFrameMs,
                        State->Stats.LastCpuFenceWaitMs, State->Stats.LastCpuAcquireWaitMs,
                        State->Stats.LastGpuFrameMs, State->Stats.SmoothedGpuFrameMs, State->Stats.GpuGBufferMs, State->Stats.GpuBinningMs,
                        State->Stats.GpuLightingMs, State->Stats.GpuCompositionMs, State->Stats.DrawCalls,
                        State->Stats.LightCount, State->Stats.ClusterCount, State->Stats.Width, State->Stats.Height);
        }
        if ((State->Frame % 300) == 0)
        {
                snprintf(Mark, sizeof(Mark), "frame %llu", (unsigned long long)State->Frame);
                Crash_Mark(Mark);
        }
        ++State->Frame;
}

// Frame callback of the modal move / size loop: the main loop is blocked
// inside Ui_PollEvents for the whole drag, so rendering continues from here.

static void ClientModalFrame(void* UserData)
{
        ClientFrame((ClientState*)UserData, false);
}

int main()
{
        MemoryInitParams MemoryParams;
        UiParams UiArguments;
        RendererParams RendererArguments;
        UiWindowParams WindowParams;
        RendererMeshParams MeshParams;
        RendererOutputParams OutputParams;
        RendererAdapter Adapter;
        CrashParams CrashArguments;
        ClientState State;
        UiWindow* Window;
        RendererOutput* Output;
        RendererMesh* Floor;
        RendererMesh* Column;
        U32 I;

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
                Memory_Shutdown();
                return 1;
        }
        Crash_Mark("engine startup");
        // Crash_Test(); // uncomment to verify the crash handler end to end
        if (!Shaders_Initialize())
        {
                printf("shaders module failed to initialize: %s\n", Shaders_GetLastError());
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        Crash_Mark("shaders module initialized");
        memset(&UiArguments, 0, sizeof(UiArguments));
        if (!Ui_Initialize(&UiArguments))
        {
                printf("ui module failed to initialize\n");
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        Crash_Mark("ui module initialized");
        memset(&RendererArguments, 0, sizeof(RendererArguments));
        RendererArguments.Debug = true;
        if (!Renderer_Initialize(&RendererArguments))
        {
                printf("renderer module failed to initialize: %s\n", Renderer_GetLastError());
                Ui_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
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
                Renderer_Shutdown();
                Ui_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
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
                RendererMesh_Destroy(Column);
                RendererMesh_Destroy(Floor);
                UiWindow_Destroy(Window);
                Renderer_Shutdown();
                Ui_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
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
                RendererMesh_Destroy(Column);
                RendererMesh_Destroy(Floor);
                UiWindow_Destroy(Window);
                Renderer_Shutdown();
                Ui_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        Crash_Mark("renderer output created");

        memset(&State, 0, sizeof(State));
        State.Window = Window;
        State.Output = Output;
        State.Floor = Floor;
        State.Column = Column;
        State.Running = true;
        State.Vsync = true;
        for (I = 0; I < CLIENT_LIGHT_COUNT; ++I)
        {
                F32 Hue = (F32)I / (F32)CLIENT_LIGHT_COUNT;
                F32 Angle = Hue * 6.2831853f;

                State.Lights[I].Color[0] = 0.5f + 0.5f * sinf(Angle);
                State.Lights[I].Color[1] = 0.5f + 0.5f * sinf(Angle + 2.0943951f);
                State.Lights[I].Color[2] = 0.5f + 0.5f * sinf(Angle + 4.1887902f);
                State.Lights[I].Intensity = 25.0f;
                State.Lights[I].Radius = 4.0f;
        }

        // keep rendering while the window is dragged or resized
        Ui_SetFrameCallback(ClientModalFrame, &State);

        while (State.Running)
        {
                ClientFrame(&State, true);
        }

        Ui_SetFrameCallback(NULL, NULL);
        Crash_Mark("engine shutdown");
        RendererOutput_Destroy(Output);
        RendererMesh_Destroy(Column);
        RendererMesh_Destroy(Floor);
        UiWindow_Destroy(Window);
        Renderer_Shutdown();
        Ui_Shutdown();
        Shaders_Shutdown();
        Crash_Shutdown();
        Memory_Shutdown();
        return 0;
}
