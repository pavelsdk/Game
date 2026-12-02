/*
        GameLogic.c - module lifetime, the frame clock and the frame update
        (player, developer tools, camera, render).
*/

#include "GameLogic.h"

#include "Player/Player.h"
#include "DevTools/DevTools.h"
#include "../Kernel/Settings/Settings.h"
#include "../Kernel/Time/Time.h"

#include <string.h>

typedef struct GameLogicState
{
        Bool Initialized;
        Player Player;
        RendererEnvironment Environment;
} GameLogicState;

static GameLogicState GlobalGameLogic;

Bool GameLogic_Initialize(const GameLogicParams* Params)
{
        PlayerParams PlayerArguments;
        RendererEnvironment* Environment;

        if (GlobalGameLogic.Initialized)
        {
                return true;
        }
        memset(&GlobalGameLogic, 0, sizeof(GlobalGameLogic));
        memset(&PlayerArguments, 0, sizeof(PlayerArguments));
        Player_Reset(&GlobalGameLogic.Player, &PlayerArguments);
        if (Params != NULL && Params->SettingsPath != NULL)
        {
                Settings_Load(Params->SettingsPath); // picks up the player entries registered above
                Player_ApplySettings(&GlobalGameLogic.Player);
        }
        Environment = &GlobalGameLogic.Environment;
        Environment->SunDirection[0] = 0.4f;
        Environment->SunDirection[1] = -0.8f;
        Environment->SunDirection[2] = 0.3f;
        Environment->SunColor[0] = 0.25f;
        Environment->SunColor[1] = 0.23f;
        Environment->SunColor[2] = 0.2f;
        Environment->AmbientColor[0] = 0.03f;
        Environment->AmbientColor[1] = 0.03f;
        Environment->AmbientColor[2] = 0.04f;
        Environment->Exposure = 1.1f;
        DevTools_Reset();
        GlobalGameLogic.Initialized = true;
        return true;
}

void GameLogic_Shutdown()
{
        memset(&GlobalGameLogic, 0, sizeof(GlobalGameLogic));
}

Bool GameLogic_IsInitialized()
{
        return GlobalGameLogic.Initialized;
}

Bool GameLogic_Update(const GameLogicFrame* Frame)
{
        GameLogicState* State = &GlobalGameLogic;
        DevToolsFrame Tools;
        RendererCamera Camera;

        if (!State->Initialized || Frame == NULL || Frame->Window == NULL || Frame->Output == NULL)
        {
                return false;
        }
        Time_NewFrame();
        Tools.DeltaSeconds = Time_FrameDelta(); // clamped, a hitch never teleports the player

        Tools.Output = Frame->Output;
        Tools.Player = &State->Player;
        DevTools_Update(&Tools);
        Player_Update(&State->Player, Tools.DeltaSeconds);
        Player_GetCamera(&State->Player, &Camera);
        if (!RendererOutput_BeginFrame(Frame->Output, &Camera, &State->Environment, NULL, 0))
        {
                return true; // a skipped frame (minimized or not renderable), retried on the next update
        }
        return RendererOutput_EndFrame(Frame->Output);
}
