#pragma once

/*
        DevTools - the in-game developer tools, compiled in only when the
        GAMELOGIC_DEV_TOOLS preprocessor flag is set at build time (the Debug
        configurations of GameLogic.vcxproj define it; the engine stays exactly
        the same without it). While active: F1 toggles the tools, V toggles
        vsync and the stats line prints once a second.
*/

#include "../GameLogic.h"
#include "../Player/Player.h"

#if defined(GAMELOGIC_DEV_TOOLS)
#define DEVTOOLS_COMPILED 1
#else
#define DEVTOOLS_COMPILED 0
#endif

typedef struct DevToolsFrame
{
        RendererOutput* Output; // required, the tools inspect its stats
        const Player* Player; // required, the tools inspect its state
        F32 DeltaSeconds; // the frame delta the game runs with
} DevToolsFrame;

// True when the tools were compiled in (GAMELOGIC_DEV_TOOLS was set).
Bool DevTools_IsCompiled();

// True while the tools are toggled active in-game.
Bool DevTools_IsActive();

// Reset the toggle, the key edges and the stats ticker.
void DevTools_Reset();

/* Poll the tool hotkeys and print the stats readout. A no-op call when the
* tools were not compiled in. */
void DevTools_Update(const DevToolsFrame* Frame);
