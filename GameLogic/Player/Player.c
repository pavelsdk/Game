/*
        Player.c - the free-fly spectator camera (see Player.h).
*/

#include "Player.h"
#include "../Kernel/IO/IO.h"
#include "../Kernel/Settings/Settings.h"

#include <math.h>
#include <string.h>

// PlayerKeyLook: hold the right mouse button to look.
#define PLAYER_KEY_LOOK 0x05 // VK_RBUTTON

#define PLAYER_PI 3.14159265f
#define PLAYER_TWO_PI 6.28318531f
#define PLAYER_PITCH_LIMIT 1.55334306f // just under 90 degrees
#define PLAYER_FOV_Y_DEGREES 60.0f
#define PLAYER_FOV_Y_MIN 1.0f
#define PLAYER_FOV_Y_MAX 170.0f
#define PLAYER_NEAR_Z 0.1f
#define PLAYER_FAR_Z 8192.0f
#define PLAYER_SPEED_MIN 0.1f
#define PLAYER_SPEED_MAX 100000.0f
#define PLAYER_SPEED_DEFAULT 10.0f
#define PLAYER_SPEED_MULTIPLIER_DEFAULT 4.0f
#define PLAYER_SPEED_DIVISOR_DEFAULT 4.0f
#define PLAYER_MOUSE_SENSITIVITY_DEFAULT 0.0025f

enum
{
        PlayerActionMoveForward = 0,
        PlayerActionMoveBackward = 1,
        PlayerActionMoveLeft = 2,
        PlayerActionMoveRight = 3,
        PlayerActionMoveUp = 4,
        PlayerActionMoveDown = 5,
        PlayerActionSpeedUp = 6,
        PlayerActionSpeedDown = 7,
        PlayerActionSprint = 8,
        PlayerActionPrecision = 9,
        PlayerActionCount = 10
};

// Action binds: name, Win32 virtual-key code.
typedef struct PlayerBind
{
        STR Name;
        U32 Key;
} PlayerBind;

static const PlayerBind PlayerBinds[PlayerActionCount] =
{
        { "MoveForward", 0x57 }, // W
        { "MoveBackward", 0x53 }, // S
        { "MoveLeft", 0x41 }, // A
        { "MoveRight", 0x44 }, // D
        { "MoveUp", 0x45 }, // E
        { "MoveDown", 0x51 }, // Q
        { "SpeedUp", 0xDC }, // Oem_5, ']'
        { "SpeedDown", 0xDB }, // Oem_4, '['
        { "Sprint", 0x10 }, // Shift
        { "Precision", 0x11 } // Control
};

static U32 PlayerActions[PlayerActionCount];

typedef struct PlayerSettingIds
{
        U32 FovYDegrees;
        U32 MouseSensitivity;
        U32 SpeedUnitsPerSecond;
        U32 SpeedMultiplier;
        U32 SpeedDivisor;
} PlayerSettingIds;

static PlayerSettingIds PlayerSettings;

// The view basis of the current angles: Forward (yaw 0 towards -Z) and Right.
static void PlayerBasis(const Player* P, F32 Forward[3], F32 Right[3])
{
        F32 CosPitch = cosf(P->Pitch);
        F32 SinYaw = sinf(P->Yaw);
        F32 CosYaw = cosf(P->Yaw);

        Forward[0] = SinYaw * CosPitch;
        Forward[1] = sinf(P->Pitch);
        Forward[2] = -CosYaw * CosPitch;
        Right[0] = CosYaw;
        Right[1] = 0.0f;
        Right[2] = SinYaw;
}

static void PlayerRegisterControls()
{
        U32 I;

        for (I = 0; I < PlayerActionCount; I++)
        {
                PlayerActions[I] = Io_RegisterAction(PlayerBinds[I].Name);
                Io_BindActionKey(PlayerActions[I], PlayerBinds[I].Key);
        }
        PlayerSettings.FovYDegrees = Settings_RegisterFloat("Player", "FovYDegrees", PLAYER_FOV_Y_DEGREES);
        PlayerSettings.MouseSensitivity = Settings_RegisterFloat("Player", "MouseSensitivity", PLAYER_MOUSE_SENSITIVITY_DEFAULT);
        PlayerSettings.SpeedUnitsPerSecond = Settings_RegisterFloat("Player", "SpeedUnitsPerSecond", PLAYER_SPEED_DEFAULT);
        PlayerSettings.SpeedMultiplier = Settings_RegisterFloat("Player", "SpeedMultiplier", PLAYER_SPEED_MULTIPLIER_DEFAULT);
        PlayerSettings.SpeedDivisor = Settings_RegisterFloat("Player", "SpeedDivisor", PLAYER_SPEED_DIVISOR_DEFAULT);
}

void Player_Reset(Player* P, const PlayerParams* Params)
{
        PlayerParams Defaults;

        if (P == NULL)
        {
                return;
        }
        PlayerRegisterControls();
        if (Params == NULL)
        {
                memset(&Defaults, 0, sizeof(Defaults));
                Params = &Defaults;
        }
        memset(P, 0, sizeof(*P));
        P->Position[0] = Params->Position[0];
        P->Position[1] = Params->Position[1];
        P->Position[2] = Params->Position[2];
        if (P->Position[0] == 0.0f && P->Position[1] == 0.0f && P->Position[2] == 0.0f)
        {
                P->Position[1] = 2.0f;
                P->Position[2] = 8.0f;
        }
        P->Yaw = Params->YawRadians;
        P->Pitch = Params->PitchRadians;
        if (P->Pitch > PLAYER_PITCH_LIMIT)
        {
                P->Pitch = PLAYER_PITCH_LIMIT;
        }
        if (P->Pitch < -PLAYER_PITCH_LIMIT)
        {
                P->Pitch = -PLAYER_PITCH_LIMIT;
        }
        P->FovYRadians = (Params->FovYDegrees >= PLAYER_FOV_Y_MIN && Params->FovYDegrees <= PLAYER_FOV_Y_MAX ? Params->FovYDegrees : PLAYER_FOV_Y_DEGREES) * (PLAYER_PI / 180.0f);
        P->Speed = Params->SpeedUnitsPerSecond > 0.0f ? Params->SpeedUnitsPerSecond : PLAYER_SPEED_DEFAULT;
        P->SpeedMultiplier = Params->SpeedMultiplier > 0.0f ? Params->SpeedMultiplier : PLAYER_SPEED_MULTIPLIER_DEFAULT;
        P->SpeedDivisor = Params->SpeedDivisor > 0.0f ? Params->SpeedDivisor : PLAYER_SPEED_DIVISOR_DEFAULT;
        P->MouseSensitivity = Params->MouseSensitivity > 0.0f ? Params->MouseSensitivity : PLAYER_MOUSE_SENSITIVITY_DEFAULT;
}

void Player_ApplySettings(Player* P)
{
        F32 Fov;
        F32 Sensitivity;
        F32 Speed;
        F32 Multiplier;
        F32 Divisor;

        if (P == NULL || !Settings_IsInitialized())
        {
                return;
        }
        Fov = Settings_GetFloat(PlayerSettings.FovYDegrees);
        if (Fov >= PLAYER_FOV_Y_MIN && Fov <= PLAYER_FOV_Y_MAX)
        {
                P->FovYRadians = Fov * (PLAYER_PI / 180.0f);
        }
        Sensitivity = Settings_GetFloat(PlayerSettings.MouseSensitivity);
        if (Sensitivity > 0.0f)
        {
                P->MouseSensitivity = Sensitivity;
        }
        Speed = Settings_GetFloat(PlayerSettings.SpeedUnitsPerSecond);
        if (Speed > 0.0f)
        {
                P->Speed = Speed;
        }
        Multiplier = Settings_GetFloat(PlayerSettings.SpeedMultiplier);
        if (Multiplier > 0.0f)
        {
                P->SpeedMultiplier = Multiplier;
        }
        Divisor = Settings_GetFloat(PlayerSettings.SpeedDivisor);
        if (Divisor > 0.0f)
        {
                P->SpeedDivisor = Divisor;
        }
}

void Player_Update(Player* P, F32 DeltaSeconds)
{
        F32 Forward[3];
        F32 Right[3];
        F32 Move[3];
        F32 Length;
        F32 Speed;
        F32 Scale;
        I32 ForwardAxis;
        I32 StrafeAxis;
        I32 VerticalAxis;
        I32 DeltaX;
        I32 DeltaY;

        if (P == NULL)
        {
                return;
        }
        if (DeltaSeconds < 0.0f)
        {
                DeltaSeconds = 0.0f;
        }

        // Look through the grab mode while the right mouse button is held.
        Io_SetMouseGrabbed(Io_IsMouseDown(PLAYER_KEY_LOOK));
        Io_GetMouseDelta(&DeltaX, &DeltaY);
        P->Yaw += (F32)DeltaX * P->MouseSensitivity;
        P->Pitch -= (F32)DeltaY * P->MouseSensitivity;
        if (P->Pitch > PLAYER_PITCH_LIMIT)
        {
                P->Pitch = PLAYER_PITCH_LIMIT;
        }
        if (P->Pitch < -PLAYER_PITCH_LIMIT)
        {
                P->Pitch = -PLAYER_PITCH_LIMIT;
        }
        P->Yaw -= PLAYER_TWO_PI * floorf((P->Yaw + PLAYER_PI) / PLAYER_TWO_PI); // wrapped into [-pi, pi)

        // Step the base speed on the [ and ] action presses.
        if (Io_ActionPressed(PlayerActions[PlayerActionSpeedDown]))
        {
                P->Speed *= 0.8f;
        }
        if (Io_ActionPressed(PlayerActions[PlayerActionSpeedUp]))
        {
                P->Speed *= 1.25f;
        }
        if (P->Speed < PLAYER_SPEED_MIN)
        {
                P->Speed = PLAYER_SPEED_MIN;
        }
        if (P->Speed > PLAYER_SPEED_MAX)
        {
                P->Speed = PLAYER_SPEED_MAX;
        }

        // Fly along the view basis; the diagonal is normalized to full speed.
        PlayerBasis(P, Forward, Right);
        ForwardAxis = Io_ActionAxis(PlayerActions[PlayerActionMoveBackward], PlayerActions[PlayerActionMoveForward]);
        StrafeAxis = Io_ActionAxis(PlayerActions[PlayerActionMoveLeft], PlayerActions[PlayerActionMoveRight]);
        VerticalAxis = Io_ActionAxis(PlayerActions[PlayerActionMoveDown], PlayerActions[PlayerActionMoveUp]);
        Move[0] = Forward[0] * (F32)ForwardAxis + Right[0] * (F32)StrafeAxis;
        Move[1] = Forward[1] * (F32)ForwardAxis + (F32)VerticalAxis;
        Move[2] = Forward[2] * (F32)ForwardAxis + Right[2] * (F32)StrafeAxis;
        Length = sqrtf(Move[0] * Move[0] + Move[1] * Move[1] + Move[2] * Move[2]);
        if (Length > 1e-6f)
        {
                Speed = P->Speed;
                if (Io_ActionDown(PlayerActions[PlayerActionSprint]))
                {
                        Speed *= P->SpeedMultiplier;
                }
                if (Io_ActionDown(PlayerActions[PlayerActionPrecision]))
                {
                        Speed /= P->SpeedDivisor;
                }
                Scale = Speed * DeltaSeconds / Length;
                P->Position[0] += Move[0] * Scale;
                P->Position[1] += Move[1] * Scale;
                P->Position[2] += Move[2] * Scale;
        }
}

void Player_GetCamera(const Player* P, RendererCamera* Out)
{
        F32 Forward[3];
        F32 Right[3];

        if (P == NULL || Out == NULL)
        {
                return;
        }
        PlayerBasis(P, Forward, Right);
        Out->Position[0] = P->Position[0];
        Out->Position[1] = P->Position[1];
        Out->Position[2] = P->Position[2];
        Out->Target[0] = P->Position[0] + Forward[0];
        Out->Target[1] = P->Position[1] + Forward[1];
        Out->Target[2] = P->Position[2] + Forward[2];
        Out->FovYRadians = P->FovYRadians;
        Out->NearZ = PLAYER_NEAR_Z;
        Out->FarZ = PLAYER_FAR_Z;
}
