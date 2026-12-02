#pragma once

/*
        Central GameLogic Module - the game-oriented layer on top of the Kernel

        Rules
        ================================================================================
        - Call the kernel module ladder first (Memory, Crash, Shaders, FileSystem,
                        Settings, Ui, Io, Renderer), then GameLogic_Initialize(), from the main
                        thread. GameLogic_Shutdown() before the kernel modules shut down.
        - The module is main thread only and owns the frame: one GameLogic_Update
                        call starts with the input state of the frame (the client pumps the
                        events after Io_NewFrame), updates the player and the developer
                        tools and renders one frame into the output. The frame delta comes
                                from the Time module (clamped), so a hitch never teleports the
                                player.
        - Params.SettingsPath is re-loaded over the registered player settings
                        so their file values land in the player.
        - The developer tools are compiled in only when GAMELOGIC_DEV_TOOLS is
                        defined at build time (the Debug configurations define it).

        Build
        ================================================================================
        - Part of the GameLogic project (GameLogic\GameLogic.c plus the module
                        folders below), built as the static GameLogic.lib on top of
                        Kernel.lib. The client defines GAMELOGIC_STATIC alongside
                        KERNEL_STATIC to consume both libraries statically.
*/

#if defined(GAMELOGIC_STATIC)
#define GAMELOGIC_API
#elif defined(GAMELOGIC_EXPORTS)
#define GAMELOGIC_API __declspec(dllexport)
#else
#define GAMELOGIC_API __declspec(dllimport)
#endif

#include "../Kernel/Utils/Types.h"
#include "../Kernel/Renderer/Renderer.h"
#include "../Kernel/UI/UI.h"

typedef struct GameLogicParams
{
        STR Name; // reserved for future module reports, unused today
        STR SettingsPath; // optional JSON settings file, applied over the player defaults
} GameLogicParams;

GAMELOGIC_API Bool GameLogic_Initialize(const GameLogicParams* Params);

/* Reset the player state (the module allocates nothing). Safe to call twice. */
GAMELOGIC_API void GameLogic_Shutdown();

GAMELOGIC_API Bool GameLogic_IsInitialized();

typedef struct GameLogicFrame
{
        UiWindow* Window; // required, the window Output presents to
        RendererOutput* Output; // required, must stay alive until GameLogic_Shutdown
} GameLogicFrame;

/* Update the game and render one frame into Frame->Output. Returns false for
* bad arguments, before initialization, or when the renderer cannot continue
* (the client should shut down). */
GAMELOGIC_API Bool GameLogic_Update(const GameLogicFrame* Frame);
