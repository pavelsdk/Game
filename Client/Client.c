#include "../Kernel/Kernel.h"
#include "../Kernel/Memory/Memory.h"
#include "../Kernel/Shaders/Shaders.h"
#include "../Kernel/UI/UI.h"
#include "../Kernel/FileSystem/FileSystem.h"
#include "../Kernel/Logging/Logging.h"
#include "../Kernel/Logging/Crash.h"
#include "../Kernel/IO/IO.h"
#include "../Kernel/Settings/Settings.h"
#include "../Kernel/Time/Time.h"
#include "../Kernel/Threading/Threading.h"
#include "../Kernel/Jobs/Jobs.h"
#include "../Kernel/Renderer/Renderer.h"
#include "../Kernel/Gi/Gi.h"
#include "../Kernel/Textures/Textures.h"
#include "../Kernel/Materials/Materials.h"
#include "../Kernel/Gltf/Gltf.h"
#include "../Kernel/Scenes/Scenes.h"
#include "../GameLogic/GameLogic.h"

#include <stdio.h>
#include <string.h>

#define CLIENT_SETTINGS_SUBPATH "Bin\\Settings\\Settings.json" // under the game root (the executable's directory)
#define CLIENT_LOG_SUBPATH "Bin\\Logs\\Engine.log"
#define CLIENT_ASSETS_SUBPATH "Resources\\GameAssets" // the Blender glTF export target: main.gltf and the scene files
#define CLIENT_WINDOW_WIDTH_DEFAULT 1600 // windowed restore size, fullscreen overrides it
#define CLIENT_WINDOW_HEIGHT_DEFAULT 900
#define CLIENT_FRAMES_IN_FLIGHT_DEFAULT 2

typedef struct ClientSettings
{
        U32 WindowWidth; // Video section
        U32 WindowHeight;
        U32 WindowFullscreen; // start borderless fullscreen
        U32 WindowVsync; // the output presents with FIFO vsync
        U32 RendererDebug; // Renderer section: validation layer and debug messenger
        U32 FramesInFlight; // swapchain frame slots
        U32 AntiAliasing; // temporal antialiasing (subpixel jitter + history resolve)
        U32 Shadows; // the sun shadow cascades
        U32 LocalShadows; // the PhosphorShadows local light pages
        U32 GlobalIllumination; // the PhosphorGI probe update and gather
        U32 GiQuality; // the quality value PhosphorGI and PhosphorShadows share (0..1)
} ClientSettings;

static ClientSettings ClientVideo;
static C8 ClientSettingsPath[512];
static C8 ClientLogPath[512];
static Bool ClientSettingsCreated; // first run: rewritten once the GameLogic player section is registered
static TexturesParams ClientTexturesArguments;
static MaterialsParams ClientMaterialsArguments;
static GltfParams ClientGltfArguments;
static ScenesParams ClientScenesArguments;
static GiParams ClientGiArguments;
static C8 ClientAssetsPath[512];

static void ClientRegisterSettings()
{
        ClientVideo.WindowWidth = Settings_RegisterInt("Video", "Width", CLIENT_WINDOW_WIDTH_DEFAULT);
        ClientVideo.WindowHeight = Settings_RegisterInt("Video", "Height", CLIENT_WINDOW_HEIGHT_DEFAULT);
        ClientVideo.WindowFullscreen = Settings_RegisterBool("Video", "Fullscreen", true);
        ClientVideo.WindowVsync = Settings_RegisterBool("Video", "Vsync", true);
        ClientVideo.RendererDebug = Settings_RegisterBool("Renderer", "Debug", true);
        ClientVideo.FramesInFlight = Settings_RegisterInt("Renderer", "FramesInFlight", CLIENT_FRAMES_IN_FLIGHT_DEFAULT);
        ClientVideo.AntiAliasing = Settings_RegisterBool("Renderer", "AntiAliasing", true);
        ClientVideo.Shadows = Settings_RegisterBool("Renderer", "Shadows", true);
        ClientVideo.LocalShadows = Settings_RegisterBool("Renderer", "LocalShadows", true);
        ClientVideo.GlobalIllumination = Settings_RegisterBool("Renderer", "GlobalIllumination", true);
        ClientVideo.GiQuality = Settings_RegisterFloat("Renderer", "GiQuality", 1.0f);
}

// Full path of a game root sub path; a missing executable directory keeps
// the plain relative sub path (the working directory).
static void ClientBuildPath(C8* Dst, ISize Capacity, STR SubPath)
{
        C8 Root[384];

        if (FileSystem_ExeDirectory(Root, (ISize)sizeof(Root)) && FileSystem_PathJoin(Dst, Capacity, Root, SubPath) != (ISize)-1)
        {
                return;
        }
        if (SubPath != NULL)
        {
                USize Length = strlen(SubPath);

                if (Length < (USize)Capacity)
                {
                        memcpy(Dst, SubPath, Length + 1);
                }
        }
}

// Create every missing directory level of the parent of the file path.
static void ClientCreateDirectories(STR FilePath)
{
        C8 Dir[512];
        ISize I;
        ISize Length;

        if (FilePath == NULL)
        {
                return;
        }
        Length = (ISize)strlen(FilePath);
        if (Length <= 0 || Length >= (ISize)sizeof(Dir))
        {
                return;
        }
        memcpy(Dir, FilePath, (USize)Length + 1);
        for (I = 0; I < Length; I++)
        {
                if (Dir[I] == '\\' || Dir[I] == '/')
                {
                        C8 Separator = Dir[I];

                        Dir[I] = '\0';
                        FileSystem_CreateDirectory(Dir); // an existing level just fails, ignored
                        Dir[I] = Separator;
                }
        }
}

/* Load the settings file over the registry; on the first run (like the
* renderer pipeline cache) create it with the code defaults so the player
* can edit it. A malformed file keeps the defaults. */
static void ClientLoadSettings()
{
        if (FileSystem_Exists(ClientSettingsPath))
        {
                if (!Settings_Load(ClientSettingsPath))
                {
                        Logging_Write(LoggingLevelWarning, LoggingCategoryEngine, "settings file is malformed, the defaults stay");
                }
                return;
        }
        ClientCreateDirectories(ClientSettingsPath);
        if (Settings_Save(ClientSettingsPath))
        {
                ClientSettingsCreated = true;
                Logging_Write(LoggingLevelInfo, LoggingCategoryEngine, "settings file created with the defaults: %s", ClientSettingsPath);
        }
        else
        {
                Logging_Write(LoggingLevelWarning, LoggingCategoryEngine, "settings file cannot be created, the defaults stay");
        }
}

// Reverse of the startup ladder from whatever stage was reached; the
// destroys are NULL-safe, so a failed stage just falls through.
static void ClientShutdown(UiWindow* Window, RendererOutput* Output)
{
        GameLogic_Shutdown();
        RendererOutput_Destroy(Output);
        Io_Shutdown(); // detaches the window and restores its previous callback
        UiWindow_Destroy(Window);
        Scenes_Shutdown(); // the active scene dies before the glTF module that owns the loads
        Gltf_Shutdown(); // destroys every scene and pending load before its modules go away
        Materials_Shutdown();
        Textures_Shutdown();
        Gi_Shutdown(); // the clip state goes before the renderer it will record through
        Renderer_Shutdown();
        Ui_Shutdown();
        Shaders_Shutdown();
        Settings_Shutdown();
        FileSystem_Shutdown();
        Jobs_Shutdown(); // joins the worker pool before the threading module goes away
        Threading_Shutdown();
        Time_Shutdown();
        Memory_SetReportSink(NULL); // back to the default sink before Logging goes away
        Logging_Shutdown();
        Crash_Shutdown();
        Memory_Shutdown();
}

int main()
{
        MemoryInitParams MemoryParams;
        CrashParams CrashArguments;
        LoggingParams LoggingArguments;
        TimeParams TimeArguments;
        ThreadingParams ThreadingArguments;
        JobsParams JobsArguments;
        FileSystemParams FileSystemArguments;
        SettingsParams SettingsArguments;
        UiParams UiArguments;
        IoParams IoArguments;
        RendererParams RendererArguments;
        RendererAdapter Adapter;
        UiWindowParams WindowParams;
        RendererOutputParams OutputParams;
        GameLogicParams GameLogicArguments;
        GameLogicFrame Frame;
        UiWindow* Window;
        RendererOutput* Output;
        I32 WindowWidth;
        I32 WindowHeight;
        Bool WindowFullscreen;
        Bool Running = true;

        memset(&MemoryParams, 0, sizeof(MemoryParams));
        MemoryParams.ReserveBytes = (ISize)8 << 30; // the content pipeline arenas are 1 GiB each; the reservation is address space only, pages commit on use
        if (!Memory_Initialize(&MemoryParams))
        {
                printf("memory module failed to initialize\n");
                return 1;
        }
        memset(&CrashArguments, 0, sizeof(CrashArguments));
        if (!Crash_Initialize(&CrashArguments))
        {
                printf("crash module failed to initialize\n");
                return 1;
        }
        Crash_Mark("engine startup");
        // Crash_Test(); // uncomment to verify the crash handler end to end
        ClientBuildPath(ClientSettingsPath, (ISize)sizeof(ClientSettingsPath), CLIENT_SETTINGS_SUBPATH);
        ClientBuildPath(ClientLogPath, (ISize)sizeof(ClientLogPath), CLIENT_LOG_SUBPATH);
        memset(&LoggingArguments, 0, sizeof(LoggingArguments));
        LoggingArguments.Path = ClientLogPath;
        LoggingArguments.Console = true;
        if (!Logging_Initialize(&LoggingArguments))
        {
                printf("logging module failed to initialize\n");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Memory_SetReportSink(Logging_MemorySink); // memory reports join the log file
        Logging_Write(LoggingLevelInfo, LoggingCategoryEngine, "kernel version is %s", Kernel_GetVersion());
        Crash_Mark("logging module initialized");
        memset(&TimeArguments, 0, sizeof(TimeArguments));
        if (!Time_Initialize(&TimeArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryEngine, "time module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("time module initialized");
        memset(&ThreadingArguments, 0, sizeof(ThreadingArguments));
        if (!Threading_Initialize(&ThreadingArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryEngine, "threading module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("threading module initialized");
        memset(&JobsArguments, 0, sizeof(JobsArguments));
        if (!Jobs_Initialize(&JobsArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryEngine, "jobs module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Logging_Write(LoggingLevelInfo, LoggingCategoryEngine, "jobs workers: %u", Jobs_GetWorkerCount());
        Crash_Mark("jobs module initialized");
        if (!Shaders_Initialize())
        {
                Logging_Write(LoggingLevelError, LoggingCategoryEngine, "shaders module failed to initialize: %s", Shaders_GetLastError());
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("shaders module initialized");
        memset(&FileSystemArguments, 0, sizeof(FileSystemArguments));
        if (!FileSystem_Initialize(&FileSystemArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryEngine, "file system module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("file system module initialized");
        memset(&SettingsArguments, 0, sizeof(SettingsArguments));
        if (!Settings_Initialize(&SettingsArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryEngine, "settings module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        ClientRegisterSettings();
        ClientLoadSettings();
        Crash_Mark("settings module initialized");
        memset(&UiArguments, 0, sizeof(UiArguments));
        if (!Ui_Initialize(&UiArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryEngine, "ui module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("ui module initialized");
        memset(&IoArguments, 0, sizeof(IoArguments));
        if (!Io_Initialize(&IoArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryEngine, "io module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("io module initialized");
        memset(&RendererArguments, 0, sizeof(RendererArguments));
        RendererArguments.Debug = Settings_GetBool(ClientVideo.RendererDebug);
        if (!Renderer_Initialize(&RendererArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryRenderer, "renderer module failed to initialize: %s", Renderer_GetLastError());
                ClientShutdown(NULL, NULL);
                return 1;
        }
        memset(&Adapter, 0, sizeof(Adapter));
        Renderer_GetAdapter(&Adapter);
        Logging_Write(LoggingLevelInfo, LoggingCategoryRenderer, "renderer adapter: %s (%u MiB dedicated)", Adapter.Name, (U32)(Adapter.DedicatedVideoBytes >> 20));
        Crash_Mark("renderer module initialized");
        memset(&ClientGiArguments, 0, sizeof(ClientGiArguments));
        if (!Gi_Initialize(&ClientGiArguments)) // the defaults of the design document: 5 SDF clips, 128 texels, 0.15 m voxels, quality 1
        {
                Logging_Write(LoggingLevelError, LoggingCategoryRenderer, "gi module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        // the quality value the GI and the local light shadows share (the design
        // documents' section 8): the probe sample count, the visibility tier and
        // the page refresh budget scale with it, the active switch turns the
        // probe update and the gather off (the flat ambient shades instead)
        Gi_SetQuality(Settings_GetFloat(ClientVideo.GiQuality));
        Gi_SetActive(Settings_GetBool(ClientVideo.GlobalIllumination));
        Crash_Mark("gi module initialized");
        memset(&ClientTexturesArguments, 0, sizeof(ClientTexturesArguments));
        if (!Textures_Initialize(&ClientTexturesArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryAssets, "textures module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("textures module initialized");
        memset(&ClientMaterialsArguments, 0, sizeof(ClientMaterialsArguments));
        if (!Materials_Initialize(&ClientMaterialsArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryAssets, "materials module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        memset(&ClientGltfArguments, 0, sizeof(ClientGltfArguments));
        if (!Gltf_Initialize(&ClientGltfArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryAssets, "gltf module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        ClientBuildPath(ClientAssetsPath, (ISize)sizeof(ClientAssetsPath), CLIENT_ASSETS_SUBPATH);
        memset(&ClientScenesArguments, 0, sizeof(ClientScenesArguments));
        ClientScenesArguments.RootPath = ClientAssetsPath;
        if (!Scenes_Initialize(&ClientScenesArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryAssets, "scenes module failed to initialize");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("content pipeline modules initialized");

        WindowWidth = Settings_GetInt(ClientVideo.WindowWidth);
        WindowHeight = Settings_GetInt(ClientVideo.WindowHeight);
        if (WindowWidth <= 0 || WindowHeight <= 0) // a broken file keeps the defaults
        {
                WindowWidth = CLIENT_WINDOW_WIDTH_DEFAULT;
                WindowHeight = CLIENT_WINDOW_HEIGHT_DEFAULT;
        }
        WindowFullscreen = Settings_GetBool(ClientVideo.WindowFullscreen);

        memset(&WindowParams, 0, sizeof(WindowParams));
        WindowParams.Title = "Phosphor";
        WindowParams.Width = WindowWidth; // windowed restore size, fullscreen overrides it
        WindowParams.Height = WindowHeight;
        WindowParams.Monitor = -1; // monitor the window is on
        if (WindowFullscreen)
        {
                WindowParams.Flags = UiWindowFlagFullscreen;
        }
        Window = UiWindow_Create(&WindowParams);
        if (Window == NULL)
        {
                Logging_Write(LoggingLevelError, LoggingCategoryEngine, "window creation failed");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("window created");
        if (!Io_AttachWindow(Window))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryEngine, "window attach failed");
                ClientShutdown(Window, NULL);
                return 1;
        }

        memset(&OutputParams, 0, sizeof(OutputParams));
        OutputParams.Window = Window;
        OutputParams.FramesInFlight = (U32)Settings_GetInt(ClientVideo.FramesInFlight); // the renderer clamps it into [1, RENDERER_MAX_FRAMES]
        OutputParams.Vsync = Settings_GetBool(ClientVideo.WindowVsync);
        OutputParams.AntiAliasing = Settings_GetBool(ClientVideo.AntiAliasing); // the TAA resolve runs either way, this toggles jitter + history
        OutputParams.Shadows = Settings_GetBool(ClientVideo.Shadows); // the sun shadow cascades of the Renderer settings section
        OutputParams.LocalShadows = Settings_GetBool(ClientVideo.LocalShadows); // the PhosphorShadows local light pages of the same section
        Output = RendererOutput_Create(&OutputParams);
        if (Output == NULL)
        {
                Logging_Write(LoggingLevelError, LoggingCategoryRenderer, "renderer output creation failed");
                ClientShutdown(Window, NULL);
                return 1;
        }
        Crash_Mark("renderer output created");

        memset(&GameLogicArguments, 0, sizeof(GameLogicArguments));
        GameLogicArguments.SettingsPath = ClientSettingsPath;
        if (!GameLogic_Initialize(&GameLogicArguments))
        {
                Logging_Write(LoggingLevelError, LoggingCategoryGame, "game logic failed to initialize");
                ClientShutdown(Window, Output);
                return 1;
        }
        if (ClientSettingsCreated)
        {
                Settings_Save(ClientSettingsPath); // the player section registered above joins the created file
        }
        Crash_Mark("game logic initialized");

        Frame.Window = Window;
        Frame.Output = Output;
        while (Running)
        {
                Io_NewFrame();
                Ui_PollEvents();
                Jobs_RunCompletions(); // worker results land on the main thread before the frame consumes them
                if (UiWindow_ShouldClose(Window) || Ui_ShouldQuit() || Scenes_ShouldQuit() || Io_IsKeyDown(0x1B)) // ESC, or the Quit logic of the scene
                {
                        Running = false;
                }
                if (!GameLogic_Update(&Frame))
                {
                        Running = false;
                }
        }

        Crash_Mark("engine shutdown");
        ClientShutdown(Window, Output);
        return 0;
}
