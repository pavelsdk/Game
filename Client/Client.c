#include "../Kernel/Kernel.h"
#include "../Kernel/Memory/Memory.h"
#include "../Kernel/Shaders/Shaders.h"
#include "../Kernel/UI/UI.h"
#include "../Kernel/Renderer/Renderer.h"
#include "../Kernel/FileSystem/FileSystem.h"
#include "../Kernel/Map/Map.h"
#include "../Kernel/Asset/Asset.h"
#include "../Kernel/Logging/Crash.h"

#include <windows.h> // QueryPerformanceCounter / ClipCursor of the client

#include <stdio.h>
#include <string.h>
#include <math.h>

// Torches along both arcades and both floors, plus colored movers in the hall.
#define CLIENT_TORCH_COUNT 36
#define CLIENT_MOVER_COUNT 8
#define CLIENT_LIGHT_COUNT (CLIENT_TORCH_COUNT + CLIENT_MOVER_COUNT)

// Mouse look sensitivity, radians per pixel.
#define CLIENT_MOUSE_SENSITIVITY 0.0022f

// Pitch clamp, a hair under straight up / down.
#define CLIENT_PITCH_LIMIT 1.5533f

// Everything one frame touches, shared with the modal move / size callback
// (the main loop is blocked inside Ui_PollEvents while that runs).

typedef struct ClientState
{
        UiWindow* Window;
        RendererOutput* Output;
        Map* World;
        F32 Min[3]; // world bounds of the loaded map
        F32 Max[3];
        F32 Diagonal; // world diagonal, scales speed, eye height and lights
        RendererLight Lights[CLIENT_LIGHT_COUNT];
        RendererStats Stats;
        F64 LastSeconds; // 0 until the first frame
        F32 Position[3]; // fps camera eye
        F32 Velocity[3]; // smoothed movement velocity
        F32 Yaw;
        F32 Pitch;
        Bool Fly; // F: fly instead of walking on the raycast ground
        Bool Captured; // the mouse is captured for look
        F32 SpeedScale; // wheel scaled movement speed multiplier
        Bool EscKeyDown; // ESC is edge detected: release first, quit on the next press
        Bool Vsync;
        Bool VKeyDown;
        Bool FKeyDown;
        U64 Frame;
        Bool Running;
} ClientState;

// Seconds on the high resolution clock.

static F64 ClientSeconds()
{
        LARGE_INTEGER Frequency;
        LARGE_INTEGER Counter;

        QueryPerformanceFrequency(&Frequency);
        QueryPerformanceCounter(&Counter);
        return (F64)Counter.QuadPart / (F64)Frequency.QuadPart;
}

// Mouse capture: hide the cursor, warp it to the window center and clip it to
// the client area so the look never hits a screen edge. Released by ESC, a
// window blur (alt tab) or shutdown.

static void ClientCenterMouse(ClientState* State)
{
        I32 WindowX;
        I32 WindowY;
        I32 Width;
        I32 Height;

        UiWindow_GetPosition(State->Window, &WindowX, &WindowY);
        UiWindow_GetSize(State->Window, &Width, &Height);
        Ui_SetCursorPosition(WindowX + Width / 2, WindowY + Height / 2);
}

static void ClientCaptureMouse(ClientState* State)
{
        HWND Handle;
        RECT Rect;
        POINT LeftTop;
        POINT RightBottom;

        if (State->Captured)
        {
                return;
        }
        State->Captured = true;
        UiWindow_SetCursor(State->Window, UiCursorHidden);
        ClientCenterMouse(State);
        Handle = (HWND)UiWindow_GetHandle(State->Window);
        if (Handle != NULL)
        {
                GetClientRect(Handle, &Rect);
                LeftTop.x = Rect.left;
                LeftTop.y = Rect.top;
                RightBottom.x = Rect.right;
                RightBottom.y = Rect.bottom;
                ClientToScreen(Handle, &LeftTop);
                ClientToScreen(Handle, &RightBottom);
                Rect.left = LeftTop.x;
                Rect.top = LeftTop.y;
                Rect.right = RightBottom.x;
                Rect.bottom = RightBottom.y;
                ClipCursor(&Rect);
        }
}

static void ClientReleaseMouse(ClientState* State)
{
        if (!State->Captured)
        {
                return;
        }
        State->Captured = false;
        UiWindow_SetCursor(State->Window, UiCursorArrow);
        ClipCursor(NULL);
}

// Window events: a lost focus releases the capture (alt tab, other windows),
// the wheel scales the movement speed of the free fly / walk camera.

static void ClientEvent(const UiEvent* Event)
{
        ClientState* State = (ClientState*)Event->UserData;

        if (State == NULL)
        {
                return;
        }
        if (Event->Type == UiEventWindowBlur)
        {
                ClientReleaseMouse(State);
        }
        else if (Event->Type == UiEventMouseWheel)
        {
                F32 Scale = State->SpeedScale * (Event->WheelDelta > 0 ? 1.25f : 0.8f);

                if (Scale < 0.25f)
                {
                        Scale = 0.25f;
                }
                if (Scale > 16.0f)
                {
                        Scale = 16.0f;
                }
                State->SpeedScale = Scale;
        }
}

// The fps camera: WASD relative to the yaw, look with the captured mouse, fly
// (E / Q, Space / Ctrl) or walk on the raycast ground, Shift sprints.

static void ClientMove(ClientState* State, F32 Delta)
{
        F32 CosPitch = cosf(State->Pitch);
        F32 SinPitch = sinf(State->Pitch);
        F32 Forward[3];
        F32 Flat[3];
        F32 Right[3];
        F32 Wish[3];
        F32 WishLength;
        F32 Speed;
        F32 Blend;
        F32 Margin;
        Bool Sprint;

        Forward[0] = sinf(State->Yaw) * CosPitch;
        Forward[1] = SinPitch;
        Forward[2] = -cosf(State->Yaw) * CosPitch;
        Flat[0] = sinf(State->Yaw);
        Flat[1] = 0.0f;
        Flat[2] = -cosf(State->Yaw);
        Right[0] = cosf(State->Yaw);
        Right[1] = 0.0f;
        Right[2] = sinf(State->Yaw);
        Wish[0] = 0.0f;
        Wish[1] = 0.0f;
        Wish[2] = 0.0f;
        if (Ui_IsKeyDown(0x57)) // W
        {
                Wish[0] += State->Fly ? Forward[0] : Flat[0];
                Wish[1] += State->Fly ? Forward[1] : Flat[1];
                Wish[2] += State->Fly ? Forward[2] : Flat[2];
        }
        if (Ui_IsKeyDown(0x53)) // S
        {
                Wish[0] -= State->Fly ? Forward[0] : Flat[0];
                Wish[1] -= State->Fly ? Forward[1] : Flat[1];
                Wish[2] -= State->Fly ? Forward[2] : Flat[2];
        }
        if (Ui_IsKeyDown(0x44)) // D
        {
                Wish[0] += Right[0];
                Wish[1] += Right[1];
                Wish[2] += Right[2];
        }
        if (Ui_IsKeyDown(0x41)) // A
        {
                Wish[0] -= Right[0];
                Wish[1] -= Right[1];
                Wish[2] -= Right[2];
        }
        if (State->Fly)
        {
                if (Ui_IsKeyDown(0x45) || Ui_IsKeyDown(0x20)) // E, Space
                {
                        Wish[1] += 1.0f;
                }
                if (Ui_IsKeyDown(0x51) || Ui_IsKeyDown(0x11)) // Q, Ctrl
                {
                        Wish[1] -= 1.0f;
                }
        }
        WishLength = sqrtf(Wish[0] * Wish[0] + Wish[1] * Wish[1] + Wish[2] * Wish[2]);
        if (WishLength > 0.000001f)
        {
                Wish[0] /= WishLength;
                Wish[1] /= WishLength;
                Wish[2] /= WishLength;
        }
        Sprint = Ui_IsKeyDown(0x10); // Shift
        Speed = State->Diagonal * (Sprint ? 0.22f : 0.055f) * State->SpeedScale;
        Blend = Delta * 8.0f;
        if (Blend > 1.0f)
        {
                Blend = 1.0f;
        }
        State->Velocity[0] += (Wish[0] * Speed - State->Velocity[0]) * Blend;
        State->Velocity[1] += (Wish[1] * Speed - State->Velocity[1]) * Blend;
        State->Velocity[2] += (Wish[2] * Speed - State->Velocity[2]) * Blend;
        State->Position[0] += State->Velocity[0] * Delta;
        State->Position[1] += State->Velocity[1] * Delta;
        State->Position[2] += State->Velocity[2] * Delta;
        if (!State->Fly)
        {
                // walk: clamp the eye above the ground the down ray hits
                F32 Down[3] = { 0.0f, -1.0f, 0.0f };
                MapRaycastHit Hit;
                F32 Eye = State->Diagonal * 0.028f;
                F32 Rise;

                if (Eye < 0.3f)
                {
                        Eye = 0.3f;
                }
                if (Map_Raycast(State->World, State->Position, Down, State->Diagonal, &Hit))
                {
                        Rise = Delta * 10.0f;
                        if (Rise > 1.0f)
                        {
                                Rise = 1.0f;
                        }
                        State->Position[1] += (Hit.Point[1] + Eye - State->Position[1]) * Rise;
                }
        }
        // walking stays inside the world bounds, flying is free
        if (!State->Fly)
        {
                Margin = State->Diagonal * 0.25f;
                State->Position[0] = State->Position[0] < State->Min[0] - Margin ? State->Min[0] - Margin : State->Position[0];
                State->Position[0] = State->Position[0] > State->Max[0] + Margin ? State->Max[0] + Margin : State->Position[0];
                State->Position[1] = State->Position[1] < State->Min[1] - 0.5f ? State->Min[1] - 0.5f : State->Position[1];
                State->Position[1] = State->Position[1] > State->Max[1] + Margin ? State->Max[1] + Margin : State->Position[1];
                State->Position[2] = State->Position[2] < State->Min[2] - Margin ? State->Min[2] - Margin : State->Position[2];
                State->Position[2] = State->Position[2] > State->Max[2] + Margin ? State->Max[2] + Margin : State->Position[2];
        }
}

/* One frame: input, camera, lights, draw and stats. PollEvents is false
* when the modal move / size callback runs the frame (the modal loop owns the
* message pump for the duration). */

static void ClientFrame(ClientState* State, Bool PollEvents)
{
        RendererCamera Camera;
        RendererEnvironment Environment;
        C8 Mark[32];
        Bool KeyNow;
        F64 Now;
        F32 Delta;
        U32 I;

        if (PollEvents)
        {
                Ui_PollEvents();
        }
        if (UiWindow_ShouldClose(State->Window) || Ui_ShouldQuit())
        {
                State->Running = false;
        }
        KeyNow = Ui_IsKeyDown(0x1B); // ESC: release the capture first, quit on the next press
        if (KeyNow && !State->EscKeyDown)
        {
                if (State->Captured)
                {
                        ClientReleaseMouse(State);
                }
                else
                {
                        State->Running = false;
                }
        }
        State->EscKeyDown = KeyNow;

        // V toggles vsync at runtime (edge detected against autorepeat)
        KeyNow = Ui_IsKeyDown(0x56);
        if (KeyNow && !State->VKeyDown)
        {
                State->Vsync = !State->Vsync;
                RendererOutput_SetVsync(State->Output, State->Vsync);
                printf("vsync %s\n", State->Vsync ? "on (FIFO)" : "off (mailbox / immediate)");
        }
        State->VKeyDown = KeyNow;

        // F toggles between walking on the ground and free flying
        KeyNow = Ui_IsKeyDown(0x46);
        if (KeyNow && !State->FKeyDown)
        {
                State->Fly = !State->Fly;
                State->Velocity[1] = 0.0f;
                printf("%s mode\n", State->Fly ? "fly" : "walk");
        }
        State->FKeyDown = KeyNow;

        // a click captures the mouse for the look
        if (!State->Captured && Ui_IsMouseDown(0x01))
        {
                ClientCaptureMouse(State);
        }

        Now = ClientSeconds();
        Delta = State->LastSeconds > 0.0 ? (F32)(Now - State->LastSeconds) : 0.0f;
        if (Delta > 0.1f || Delta < 0.0f)
        {
                Delta = 0.1f; // a modal drag, a debug break or a lost clock must not jump the camera
        }
        State->LastSeconds = Now;

        if (State->Captured)
        {
                I32 MouseX;
                I32 MouseY;
                I32 Width;
                I32 Height;

                UiWindow_GetSize(State->Window, &Width, &Height);
                UiWindow_GetMousePosition(State->Window, &MouseX, &MouseY);
                State->Yaw += (F32)(MouseX - Width / 2) * CLIENT_MOUSE_SENSITIVITY;
                State->Pitch -= (F32)(MouseY - Height / 2) * CLIENT_MOUSE_SENSITIVITY;
                if (State->Pitch > CLIENT_PITCH_LIMIT)
                {
                        State->Pitch = CLIENT_PITCH_LIMIT;
                }
                if (State->Pitch < -CLIENT_PITCH_LIMIT)
                {
                        State->Pitch = -CLIENT_PITCH_LIMIT;
                }
                ClientCenterMouse(State);
        }
        ClientMove(State, Delta);

        Camera.Position[0] = State->Position[0];
        Camera.Position[1] = State->Position[1];
        Camera.Position[2] = State->Position[2];
        Camera.Target[0] = State->Position[0] + sinf(State->Yaw) * cosf(State->Pitch);
        Camera.Target[1] = State->Position[1] + sinf(State->Pitch);
        Camera.Target[2] = State->Position[2] - cosf(State->Yaw) * cosf(State->Pitch);
        Camera.FovYRadians = 1.04719755f;
        Camera.NearZ = State->Diagonal * 0.001f > 0.02f ? State->Diagonal * 0.001f : 0.02f;
        Camera.FarZ = State->Diagonal * 2.5f;

        Environment.SunDirection[0] = 0.38f;
        Environment.SunDirection[1] = -0.72f;
        Environment.SunDirection[2] = 0.44f;
        Environment.SunColor[0] = 2.2f;
        Environment.SunColor[1] = 1.9f;
        Environment.SunColor[2] = 1.5f;
        Environment.AmbientColor[0] = 0.26f;
        Environment.AmbientColor[1] = 0.28f;
        Environment.AmbientColor[2] = 0.34f;
        Environment.Exposure = 1.0f;

        // the movers drift through the hall on a slow orbit (the torches stay put)
        for (I = 0; I < CLIENT_MOVER_COUNT; ++I)
        {
                F32 Angle = (F32)(Now * 0.6f) + (F32)I / (F32)CLIENT_MOVER_COUNT * 6.2831853f;
                F32 Radius = (State->Max[0] - State->Min[0] + State->Max[2] - State->Min[2]) * 0.125f;
                RendererLight* Light = &State->Lights[CLIENT_TORCH_COUNT + I];

                Light->Position[0] = (State->Min[0] + State->Max[0]) * 0.5f + sinf(Angle) * Radius;
                Light->Position[1] = State->Min[1] + (State->Max[1] - State->Min[1]) * 0.45f + sinf(Angle * 3.0f) * State->Diagonal * 0.02f;
                Light->Position[2] = (State->Min[2] + State->Max[2]) * 0.5f + cosf(Angle) * Radius;
        }

        if (RendererOutput_BeginFrame(State->Output, &Camera, &Environment, State->Lights, CLIENT_LIGHT_COUNT))
        {
                Map_DrawFrustum(State->World, State->Output, &Camera);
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

/* Warm torches along both arcades of the long axis on both floors, plus the
* colored movers (positioned per frame). */

static void ClientSetupLights(ClientState* State)
{
        F32 ExtentX = State->Max[0] - State->Min[0];
        F32 ExtentZ = State->Max[2] - State->Min[2];
        F32 Height = State->Max[1] - State->Min[1];
        Bool AlongX = ExtentX >= ExtentZ;
        F32 Length = AlongX ? ExtentX : ExtentZ;
        F32 Width = AlongX ? ExtentZ : ExtentX;
        F32 Radius = State->Diagonal * 0.18f;
        F32 Intensity = State->Diagonal * 0.9f;
        U32 I;

        if (Radius < 1.0f)
        {
                Radius = 1.0f;
        }
        for (I = 0; I < CLIENT_TORCH_COUNT; ++I)
        {
                U32 Side = I / 18 % 2; // both sides of the hall
                U32 Floor = I % 18 / 9; // ground arcade and upper gallery
                U32 Step = I % 9;
                F32 Along = Length * (0.1f + 0.8f * ((F32)Step + 0.5f) / 9.0f);
                F32 Across = (Side ? 1.0f : -1.0f) * Width * 0.3f;
                F32 Rise = Height * (Floor ? 0.62f : 0.22f);
                RendererLight* Light = &State->Lights[I];

                Light->Position[0] = AlongX ? State->Min[0] + Along : (State->Min[0] + State->Max[0]) * 0.5f + Across;
                Light->Position[1] = State->Min[1] + Rise;
                Light->Position[2] = AlongX ? (State->Min[2] + State->Max[2]) * 0.5f + Across : State->Min[2] + Along;
                Light->Color[0] = 1.0f;
                Light->Color[1] = 0.72f;
                Light->Color[2] = 0.45f;
                Light->Intensity = Intensity;
                Light->Radius = Radius;
        }
        for (I = 0; I < CLIENT_MOVER_COUNT; ++I)
        {
                F32 Hue = (F32)I / (F32)CLIENT_MOVER_COUNT;
                F32 Angle = Hue * 6.2831853f;
                RendererLight* Light = &State->Lights[CLIENT_TORCH_COUNT + I];

                Light->Color[0] = 0.5f + 0.5f * sinf(Angle);
                Light->Color[1] = 0.5f + 0.5f * sinf(Angle + 2.0943951f);
                Light->Color[2] = 0.5f + 0.5f * sinf(Angle + 4.1887902f);
                Light->Intensity = Intensity * 0.7f;
                Light->Radius = Radius;
        }
}

int main(int ArgCount, C8** Arguments)
{
        MemoryInitParams MemoryParams;
        FileSystemParams FileSystemArguments;
        ThreadingParams ThreadingArguments;
        MapParams MapArguments;
        AssetParams AssetArguments;
        UiParams UiArguments;
        RendererParams RendererArguments;
        UiWindowParams WindowParams;
        RendererOutputParams OutputParams;
        RendererAdapter Adapter;
        CrashParams CrashArguments;
        ClientState State;
        STR AssetPath;
        C8 CachePath[ASSET_MAX_STRING];
        UiWindow* Window;
        RendererOutput* Output;
        Map* World;
        F64 LoadStart;
        F64 LoadSeconds;
        F32 WorldMin[3];
        F32 WorldMax[3];
        F32 ExtentX;
        F32 ExtentZ;
        F32 Eye;

        printf("kernel version is %s\n", Kernel_GetVersion());

        memset(&MemoryParams, 0, sizeof(MemoryParams));
        MemoryParams.ReserveBytes = (ISize)4 * 1024 * 1024 * 1024; // the map and asset gps carry 1 GiB and 512 MiB large arenas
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
        memset(&FileSystemArguments, 0, sizeof(FileSystemArguments));
        if (!FileSystem_Initialize(&FileSystemArguments))
        {
                printf("file system module failed to initialize\n");
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        memset(&ThreadingArguments, 0, sizeof(ThreadingArguments));
        if (!Threading_Initialize(&ThreadingArguments))
        {
                printf("threading module failed to initialize\n");
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        memset(&MapArguments, 0, sizeof(MapArguments));
        if (!Map_Initialize(&MapArguments))
        {
                printf("map module failed to initialize\n");
                Threading_Shutdown();
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        memset(&AssetArguments, 0, sizeof(AssetArguments));
        if (!Asset_Initialize(&AssetArguments))
        {
                printf("asset module failed to initialize\n");
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        memset(&UiArguments, 0, sizeof(UiArguments));
        if (!Ui_Initialize(&UiArguments))
        {
                printf("ui module failed to initialize\n");
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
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
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        memset(&Adapter, 0, sizeof(Adapter));
        Renderer_GetAdapter(&Adapter);
        printf("renderer adapter: %s\n", Adapter.Name);
        Crash_Mark("renderer module initialized");

        // the sponza scene through the asset module: the first load imports it
        // into the engine .pmap beside the source, later loads read that directly
        AssetPath = ArgCount > 1 ? (STR)Arguments[1] : "main_sponza\\NewSponza_Main_glTF_003.gltf";
        if (!Asset_GetCachePath(AssetPath, CachePath, sizeof(CachePath)))
        {
                printf("'%s' is not a supported asset (.pmap, .gltf)\n", AssetPath);
                Ui_Shutdown();
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Renderer_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        printf("asset '%s'\n", AssetPath);
        printf("%s '%s'\n", FileSystem_Exists(CachePath) ? "loading engine asset" : "importing (one time), engine asset",
                CachePath);
        LoadStart = ClientSeconds();
        World = Asset_Load(AssetPath);
        LoadSeconds = ClientSeconds() - LoadStart;
        if (World == NULL)
        {
                printf("asset load failed: %s\n", Asset_GetLastError());
                printf("drop the main_sponza folder next to the executable\n");
                Ui_Shutdown();
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Renderer_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        Crash_Mark("world asset loaded");
        printf("world loaded in %.2f s: %u entities, %u meshes, %u materials\n",
                LoadSeconds, Map_GetEntityCount(World), Map_GetMeshCount(World), Map_GetMaterialCount(World));
        Map_GetBounds(World, WorldMin, WorldMax);
        printf("world bounds [%.1f %.1f %.1f] .. [%.1f %.1f %.1f]\n",
                WorldMin[0], WorldMin[1], WorldMin[2], WorldMax[0], WorldMax[1], WorldMax[2]);
        {
                // an untextured material shades flat, so report how many bind one
                U32 Total = Map_GetMaterialCount(World);
                U32 Textured = 0;
                U32 Mi;

                for (Mi = 0; Mi < Total; ++Mi)
                {
                        MapMaterialInfo Material;

                        if (Map_GetMaterial(World, Mi, &Material)
                                && (Material.DiffuseTexture != NULL || Material.NormalTexture != NULL
                                        || Material.RoughnessMetallicTexture != NULL))
                        {
                                ++Textured;
                        }
                }
                printf("materials: %u of %u bind textures (edges above %d are downscaled at load)\n",
                        Textured, Total, MAP_TEXTURE_MAX_DIMENSION);
        }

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
                Map_Destroy(World);
                Ui_Shutdown();
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Renderer_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        Crash_Mark("window created");

        memset(&OutputParams, 0, sizeof(OutputParams));
        OutputParams.Window = Window;
        OutputParams.FramesInFlight = 2;
        OutputParams.Vsync = true;
        Output = RendererOutput_Create(&OutputParams);
        if (Output == NULL)
        {
                printf("renderer output creation failed\n");
                UiWindow_Destroy(Window);
                Map_Destroy(World);
                Ui_Shutdown();
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Renderer_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        Crash_Mark("renderer output created");

        memset(&State, 0, sizeof(State));
        State.Window = Window;
        State.Output = Output;
        State.World = World;
        memcpy(State.Min, WorldMin, sizeof(State.Min));
        memcpy(State.Max, WorldMax, sizeof(State.Max));
        State.Diagonal = sqrtf((State.Max[0] - State.Min[0]) * (State.Max[0] - State.Min[0])
                + (State.Max[1] - State.Min[1]) * (State.Max[1] - State.Min[1])
                + (State.Max[2] - State.Min[2]) * (State.Max[2] - State.Min[2]));
        if (State.Diagonal < 0.1f)
        {
                State.Diagonal = 0.1f;
        }
        // spawn in the center of the hall on the ground, looking down the long axis
        ExtentX = State.Max[0] - State.Min[0];
        ExtentZ = State.Max[2] - State.Min[2];
        Eye = State.Diagonal * 0.028f;
        if (Eye < 0.3f)
        {
                Eye = 0.3f;
        }
        State.Position[0] = (State.Min[0] + State.Max[0]) * 0.5f;
        State.Position[1] = State.Min[1] + Eye;
        State.Position[2] = (State.Min[2] + State.Max[2]) * 0.5f;
        State.Yaw = ExtentX >= ExtentZ ? 1.5707963f : 3.1415927f;
        State.Pitch = -0.06f;
        State.Running = true;
        State.Vsync = true;
        State.Fly = true; // start as a free fly camera, F drops onto the ground
        State.SpeedScale = 1.0f;
        ClientSetupLights(&State);
        printf("controls: click = mouse look, WASD = move, Shift = sprint, Space/E = up, Ctrl/Q = down\n");
        printf("wheel = speed, F = fly / walk, V = vsync, ESC = release mouse, ESC again = quit\n");

        UiWindow_SetEventCallback(Window, ClientEvent);
        UiWindow_SetUserData(Window, &State);

        // keep rendering while the window is dragged or resized
        Ui_SetFrameCallback(ClientModalFrame, &State);

        while (State.Running)
        {
                ClientFrame(&State, true);
        }

        Ui_SetFrameCallback(NULL, NULL);
        ClientReleaseMouse(&State);
        Crash_Mark("engine shutdown");
        RendererOutput_Destroy(Output);
        Map_Destroy(World);
        UiWindow_Destroy(Window);
        Asset_Shutdown();
        Map_Shutdown();
        Threading_Shutdown();
        FileSystem_Shutdown();
        Renderer_Shutdown();
        Ui_Shutdown();
        Shaders_Shutdown();
        Crash_Shutdown();
        Memory_Shutdown();
        return 0;
}
