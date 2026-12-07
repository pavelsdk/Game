/*
        GameLogic.c - module lifetime, the frame clock and the frame update
        (player, scene system, camera, render).
*/

#include "GameLogic.h"

#include "Player/Player.h"
#include "../Kernel/Settings/Settings.h"
#include "../Kernel/Time/Time.h"
#include "../Kernel/Logging/Logging.h"
#include "../Kernel/Utils/Utils.h"
#include "../Kernel/Scenes/Scenes.h"
#include "../Kernel/Gi/Gi.h"

#include <string.h>

typedef struct GameLogicState
{
        Bool Initialized;
        Player Player;
        RendererEnvironment Environment;
        C8 LastActivePath[SCENES_INFO_CHARS]; // the scene transitions land between updates
        C8 LastPendingPath[SCENES_INFO_CHARS];
        Bool LastPending;
        Bool LastMainFailed;
} GameLogicState;

static GameLogicState GlobalGameLogic;

// The game logic callbacks of the scene system (fired by the logic tags of the active scene)

static void GameLogicStartGame(const ScenesLogicEvent* Event, void* UserData)
{
        UTILS_UNUSED(Event);
        UTILS_UNUSED(UserData);
        Scenes_Switch("SubwayStation\\SubwayStation.gltf"); // the demo level, a Blender kit scene
}

static void GameLogicMainMenu(const ScenesLogicEvent* Event, void* UserData)
{
        UTILS_UNUSED(Event);
        UTILS_UNUSED(UserData);
        Scenes_SwitchToMain();
}

Bool GameLogic_Initialize(const GameLogicParams* Params)
{
        GameLogicState* State = &GlobalGameLogic;
        PlayerParams PlayerArguments;
        RendererEnvironment* Environment;

        if (State->Initialized)
        {
                return true;
        }
        memset(State, 0, sizeof(GameLogicState));
        memset(&PlayerArguments, 0, sizeof(PlayerArguments));
        Player_Reset(&State->Player, &PlayerArguments);
        if (Params != NULL && Params->SettingsPath != NULL)
        {
                Settings_Load(Params->SettingsPath); // picks up the player entries registered above
                Player_ApplySettings(&State->Player);
        }
        Environment = &State->Environment;
        Environment->SunDirection[0] = 0.4f;
        Environment->SunDirection[1] = -0.8f;
        Environment->SunDirection[2] = 0.3f;
        Environment->SunColor[0] = 0.25f;
        Environment->SunColor[1] = 0.23f;
        Environment->SunColor[2] = 0.2f;
        Environment->AmbientColor[0] = 0.012f; // a faint stand-in for Blender's world lighting (glTF carries no environment): neutral gray, kept dark so the flat fill never washes out the GI's bounces (the tone maps' toes boost the saturation of dark pixels, so a tinted ambient would shift every shadow's hue)
        Environment->AmbientColor[1] = 0.012f;
        Environment->AmbientColor[2] = 0.012f;
        Environment->Exposure = 1.0f; // Blender's default exposure (0 EV): the tone map below matches the viewport
        Environment->SunAngularDiameter = 0.0091829f; // Blender's default Sun Angle (0.526 degrees): the shadow penumbra of the cascades
        Environment->ToneMapping = RendererToneMapNeutral; // the Khronos PBR Neutral view transform: PBR content keeps its colour and saturation through the shoulder
        Scenes_RegisterLogic("StartGame", GameLogicStartGame, NULL);
        Scenes_RegisterLogic("MainMenu", GameLogicMainMenu, NULL);
        State->Initialized = true;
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
        RendererCamera Camera;
        RendererEnvironment Environment;
        ScenesFrame SceneFrame;
        ScenesInfo Info;
        const RendererLight* Lights;
        F32 DeltaSeconds;
        U32 LightCount = 0;

        if (!State->Initialized || Frame == NULL || Frame->Window == NULL || Frame->Output == NULL)
        {
                return false;
        }
        Time_NewFrame();
        DeltaSeconds = Time_FrameDelta(); // clamped, a hitch never teleports the player

        Player_Update(&State->Player, DeltaSeconds);
        if (!Scenes_GetCamera(&Camera))
        {
                Player_GetCamera(&State->Player, &Camera); // a scene without a camera flies the player
        }
        SceneFrame.Window = Frame->Window;
        SceneFrame.Output = Frame->Output;
        SceneFrame.Camera = Camera;
        Scenes_Update(&SceneFrame); // the click picking of the active scene's logic

        // the GI frame entry before the render: the clip origins walk with
        // the camera, the pending slab work settles for the passes
        {
                GiFrameInfo GiFrame;
                I32 Width = 0;
                I32 Height = 0;

                UiWindow_GetFramebufferSize(Frame->Window, &Width, &Height);
                memset(&GiFrame, 0, sizeof(GiFrame));
                GiFrame.ViewPosition[0] = Camera.Position[0];
                GiFrame.ViewPosition[1] = Camera.Position[1];
                GiFrame.ViewPosition[2] = Camera.Position[2];
                GiFrame.Width = Width > 0 ? (U32)Width : 0;
                GiFrame.Height = Height > 0 ? (U32)Height : 0;
                Gi_BeginFrame(&GiFrame);
        }

        // the scene state: the loads complete between updates (through Jobs_RunCompletions)
        Scenes_GetInfo(&Info);
        if (strcmp(Info.ActivePath, State->LastActivePath) != 0)
        {
                if (Info.ActivePath[0] != '\0')
                {
                        Logging_Write(LoggingLevelInfo, LoggingCategoryAssets, "scene active: %s (%u instances, %u textures, %u MiB streamed)", Info.ActivePath, Info.InstanceCount, Info.TextureCount, (U32)(Info.StreamedTextureBytes >> 20));
                        if (Info.FailedTextureCount > 0)
                        {
                                Logging_Write(LoggingLevelWarning, LoggingCategoryAssets, "scene texture loads failed: %u (unreadable or undecodable images, those materials render with their factors)", Info.FailedTextureCount);
                        }
                        {
                                F32 SunDirection[3];
                                F32 SunColor[3];

                                if (Scenes_GetSun(SunDirection, SunColor)) // the scene's directional light drives the sun
                                {
                                        Logging_Write(LoggingLevelInfo, LoggingCategoryAssets, "scene sun: direction (%.2f, %.2f, %.2f), color (%.2f, %.2f, %.2f)", SunDirection[0], SunDirection[1], SunDirection[2], SunColor[0], SunColor[1], SunColor[2]);
                                }
                                else
                                {
                                        Logging_Write(LoggingLevelInfo, LoggingCategoryAssets, "no scene sun: an interior scene - the sun, the sky and the flat ambient are off");
                                }
                        }
                }
                Utils_CopyString(State->LastActivePath, Info.ActivePath, (ISize)sizeof(State->LastActivePath));
        }
        if (State->LastPending && !Info.SwitchPending && strcmp(Info.ActivePath, State->LastPendingPath) != 0)
        {
                Logging_Write(LoggingLevelError, LoggingCategoryAssets, "scene switch failed: %s (the current scene stays)", State->LastPendingPath);
        }
        State->LastPending = Info.SwitchPending;
        Utils_CopyString(State->LastPendingPath, Info.PendingPath, (ISize)sizeof(State->LastPendingPath));
        if (Info.MainFailed && !State->LastMainFailed)
        {
                Logging_Write(LoggingLevelError, LoggingCategoryAssets, "main scene failed to load (main.gltf under the game assets root)");
        }
        State->LastMainFailed = Info.MainFailed;

        memcpy(&Environment, &State->Environment, sizeof(Environment));
        {
                F32 SunDirection[3];
                F32 SunColor[3];

                if (Scenes_GetSun(SunDirection, SunColor)) // the scene's directional light overrides the default sun
                {
                        memcpy(Environment.SunDirection, SunDirection, sizeof(SunDirection));
                        memcpy(Environment.SunColor, SunColor, sizeof(SunColor));
                }
                else
                {
                        // a scene without a directional light is an interior: the
                        // sun, the sky and their flat ambient go away entirely,
                        // the punctual lights and the GI bounces carry the scene
                        memset(Environment.SunDirection, 0, sizeof(Environment.SunDirection));
                        Environment.SunColor[0] = 0.0f;
                        Environment.SunColor[1] = 0.0f;
                        Environment.SunColor[2] = 0.0f;
                        Environment.AmbientColor[0] = 0.0f;
                        Environment.AmbientColor[1] = 0.0f;
                        Environment.AmbientColor[2] = 0.0f;
                }
        }
        Lights = Scenes_GetLights(&LightCount);
        if (Lights == NULL)
        {
                LightCount = 0;
        }
        if (!RendererOutput_BeginFrame(Frame->Output, &Camera, &Environment, Lights, LightCount))
        {
                return true; // a skipped frame (minimized or not renderable), retried on the next update
        }
        Scenes_Draw(Frame->Output);
        return RendererOutput_EndFrame(Frame->Output);
}
