#include "../Kernel/Kernel.h"
#include "../Kernel/Memory/Memory.h"
#include "../Kernel/Shaders/Shaders.h"
#include "../Kernel/UI/UI.h"
#include "../Kernel/FileSystem/FileSystem.h"
#include "../Kernel/Renderer/Renderer.h"
#include "../Kernel/Logging/Crash.h"
#include "../Kernel/IO/IO.h"
#include "../Kernel/Settings/Settings.h"
#include "../GameLogic/GameLogic.h"

#include <stdio.h>
#include <string.h>

#define CLIENT_SETTINGS_PATH "Settings.json"
#define CLIENT_WINDOW_WIDTH_DEFAULT 1600 // windowed restore size, fullscreen overrides it
#define CLIENT_WINDOW_HEIGHT_DEFAULT 900

typedef struct ClientVideoSettings
{
        U32 Width; // windowed client width, Video section
        U32 Height;
        U32 Fullscreen; // start borderless fullscreen
        U32 Vsync; // the output presents with FIFO vsync
} ClientVideoSettings;

static ClientVideoSettings ClientVideo;

static void ClientRegisterVideoSettings()
{
        ClientVideo.Width = Settings_RegisterInt("Video", "Width", CLIENT_WINDOW_WIDTH_DEFAULT);
        ClientVideo.Height = Settings_RegisterInt("Video", "Height", CLIENT_WINDOW_HEIGHT_DEFAULT);
        ClientVideo.Fullscreen = Settings_RegisterBool("Video", "Fullscreen", true);
        ClientVideo.Vsync = Settings_RegisterBool("Video", "Vsync", true);
}

// Reverse of the startup ladder from whatever stage was reached; the
// destroys are NULL-safe, so a failed stage just falls through.
static void ClientShutdown(UiWindow* Window, RendererOutput* Output)
{
        GameLogic_Shutdown();
        RendererOutput_Destroy(Output);
        Io_Shutdown(); // detaches the window and restores its previous callback
        UiWindow_Destroy(Window);
        Renderer_Shutdown();
        Ui_Shutdown();
        Shaders_Shutdown();
        Crash_Shutdown();
        Settings_Shutdown();
        FileSystem_Shutdown();
        Memory_Shutdown();
}

int main()
{
        MemoryInitParams MemoryParams;
        CrashParams CrashArguments;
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
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("engine startup");
        // Crash_Test(); // uncomment to verify the crash handler end to end
        if (!Shaders_Initialize())
        {
                printf("shaders module failed to initialize: %s\n", Shaders_GetLastError());
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("shaders module initialized");
        memset(&FileSystemArguments, 0, sizeof(FileSystemArguments));
        if (!FileSystem_Initialize(&FileSystemArguments))
        {
                printf("file system module failed to initialize\n");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("file system module initialized");
        memset(&SettingsArguments, 0, sizeof(SettingsArguments));
        if (!Settings_Initialize(&SettingsArguments))
        {
                printf("settings module failed to initialize\n");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        ClientRegisterVideoSettings();
        if (!Settings_Load(CLIENT_SETTINGS_PATH))
        {
                printf("settings file is malformed, the defaults stay\n");
        }
        Crash_Mark("settings module initialized");
        memset(&UiArguments, 0, sizeof(UiArguments));
        if (!Ui_Initialize(&UiArguments))
        {
                printf("ui module failed to initialize\n");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("ui module initialized");
        memset(&IoArguments, 0, sizeof(IoArguments));
        if (!Io_Initialize(&IoArguments))
        {
                printf("io module failed to initialize\n");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("io module initialized");
        memset(&RendererArguments, 0, sizeof(RendererArguments));
        RendererArguments.Debug = true;
        if (!Renderer_Initialize(&RendererArguments))
        {
                printf("renderer module failed to initialize: %s\n", Renderer_GetLastError());
                ClientShutdown(NULL, NULL);
                return 1;
        }
        memset(&Adapter, 0, sizeof(Adapter));
        Renderer_GetAdapter(&Adapter);
        printf("renderer adapter: %s\n", Adapter.Name);
        Crash_Mark("renderer module initialized");

        WindowWidth = Settings_GetInt(ClientVideo.Width);
        WindowHeight = Settings_GetInt(ClientVideo.Height);
        if (WindowWidth <= 0 || WindowHeight <= 0) // a broken file keeps the defaults
        {
                WindowWidth = CLIENT_WINDOW_WIDTH_DEFAULT;
                WindowHeight = CLIENT_WINDOW_HEIGHT_DEFAULT;
        }
        WindowFullscreen = Settings_GetBool(ClientVideo.Fullscreen);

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
                printf("window creation failed\n");
                ClientShutdown(NULL, NULL);
                return 1;
        }
        Crash_Mark("window created");
        if (!Io_AttachWindow(Window))
        {
                printf("window attach failed\n");
                ClientShutdown(Window, NULL);
                return 1;
        }

        memset(&OutputParams, 0, sizeof(OutputParams));
        OutputParams.Window = Window;
        OutputParams.FramesInFlight = 2;
        OutputParams.Vsync = Settings_GetBool(ClientVideo.Vsync);
        Output = RendererOutput_Create(&OutputParams);
        if (Output == NULL)
        {
                printf("renderer output creation failed\n");
                ClientShutdown(Window, NULL);
                return 1;
        }
        Crash_Mark("renderer output created");

        memset(&GameLogicArguments, 0, sizeof(GameLogicArguments));
        GameLogicArguments.SettingsPath = CLIENT_SETTINGS_PATH;
        if (!GameLogic_Initialize(&GameLogicArguments))
        {
                printf("game logic failed to initialize\n");
                ClientShutdown(Window, Output);
                return 1;
        }
        Crash_Mark("game logic initialized");

        Frame.Window = Window;
        Frame.Output = Output;
        while (Running)
        {
                Io_NewFrame();
                Ui_PollEvents();
                if (UiWindow_ShouldClose(Window) || Ui_ShouldQuit() || Io_IsKeyDown(0x1B)) // ESC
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
