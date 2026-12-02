/*
        GameLogic.c - module lifetime, the frame clock and the frame update
        (player, developer tools, camera, render).
*/

#include "GameLogic.h"

#include "Player/Player.h"
#include "DevTools/DevTools.h"
#include "../Kernel/Settings/Settings.h"

#include <windows.h>
#include <string.h>

typedef struct GameLogicState
{
        Bool Initialized;
        Player Player;
        RendererEnvironment Environment;
        I64 Frequency; // QueryPerformanceCounter ticks per second
        I64 LastCounter; // ticks of the previous update, 0 before the first
} GameLogicState;

static GameLogicState GlobalGameLogic;

static F32 GameLogicDelta(I64 Now, I64 Last, I64 Frequency)
{
        F64 Seconds = (F64)(Now - Last) / (F64)Frequency;

        if (Seconds < 0.0)
        {
                return 0.0f;
        }
        if (Seconds > 0.25) // one clamp for hitches, sleep and breakpoints
        {
                return 0.25f;
        }
        return (F32)Seconds;
}

Bool GameLogic_Initialize(const GameLogicParams* Params)
{
        PlayerParams PlayerArguments;
        RendererEnvironment* Environment;
        LARGE_INTEGER Frequency;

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
        if (QueryPerformanceFrequency(&Frequency) == 0 || Frequency.QuadPart <= 0)
        {
                return false;
        }
        GlobalGameLogic.Frequency = Frequency.QuadPart;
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
        LARGE_INTEGER Counter;

        if (!State->Initialized || Frame == NULL || Frame->Window == NULL || Frame->Output == NULL)
        {
                return false;
        }
        QueryPerformanceCounter(&Counter);
        if (State->LastCounter != 0)
        {
                Tools.DeltaSeconds = GameLogicDelta(Counter.QuadPart, State->LastCounter, State->Frequency);
        }
        else
        {
                Tools.DeltaSeconds = 0.0f; // the first frame has no previous one
        }
        State->LastCounter = Counter.QuadPart;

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
