/*
        Player.c - the free-fly spectator camera (see Player.h).
*/

#include "Player.h"

#include <math.h>
#include <string.h>

enum
{
        PlayerKeyForward = 0x57, // W
        PlayerKeyBackward = 0x53, // S
        PlayerKeyLeft = 0x41, // A
        PlayerKeyRight = 0x44, // D
        PlayerKeyDown = 0x51, // Q
        PlayerKeyUp = 0x45, // E
        PlayerKeyShift = 0x10,
        PlayerKeyControl = 0x11,
        PlayerKeySpeedDown = 0xDB, // Oem_4, '['
        PlayerKeySpeedUp = 0xDC, // Oem_5, ']'
        PlayerKeyLook = 0x05 // Vk_RButton
};

#define PLAYER_PI 3.14159265f
#define PLAYER_TWO_PI 6.28318531f
#define PLAYER_PITCH_LIMIT 1.55334306f // just under 90 degrees
#define PLAYER_FOV_Y 1.04719755f // 60 degrees
#define PLAYER_NEAR_Z 0.1f
#define PLAYER_FAR_Z 8192.0f
#define PLAYER_SPEED_MIN 0.1f
#define PLAYER_SPEED_MAX 100000.0f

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

void Player_Reset(Player* P, const PlayerParams* Params)
{
        PlayerParams Defaults;

        if (P == NULL)
        {
                return;
        }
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
        P->Speed = Params->SpeedUnitsPerSecond > 0.0f ? Params->SpeedUnitsPerSecond : 10.0f;
        P->SpeedMultiplier = Params->SpeedMultiplier > 0.0f ? Params->SpeedMultiplier : 4.0f;
        P->SpeedDivisor = Params->SpeedDivisor > 0.0f ? Params->SpeedDivisor : 4.0f;
        P->MouseSensitivity = Params->MouseSensitivity > 0.0f ? Params->MouseSensitivity : 0.0025f;
}

void Player_Update(Player* P, UiWindow* Window, F32 DeltaSeconds)
{
        F32 Forward[3];
        F32 Right[3];
        F32 Move[3];
        F32 ForwardAxis;
        F32 StrafeAxis;
        F32 VerticalAxis;
        F32 Length;
        F32 Speed;
        F32 Scale;
        Bool KeyNow;

        if (P == NULL || Window == NULL)
        {
                return;
        }
        if (DeltaSeconds < 0.0f)
        {
                DeltaSeconds = 0.0f;
        }

        // Look with the recentered cursor while the right mouse button is held.
        KeyNow = Ui_IsMouseDown(PlayerKeyLook);
        if (KeyNow)
        {
                I32 Width;
                I32 Height;
                I32 MouseX;
                I32 MouseY;
                I32 WindowX;
                I32 WindowY;

                if (!P->MouseLook)
                {
                        P->MouseLook = true;
                        UiWindow_SetCursor(Window, UiCursorHidden);
                }
                UiWindow_GetSize(Window, &Width, &Height);
                UiWindow_GetMousePosition(Window, &MouseX, &MouseY);
                P->Yaw += (F32)(MouseX - Width / 2) * P->MouseSensitivity;
                P->Pitch -= (F32)(MouseY - Height / 2) * P->MouseSensitivity;
                UiWindow_GetPosition(Window, &WindowX, &WindowY);
                Ui_SetCursorPosition(WindowX + Width / 2, WindowY + Height / 2);
        }
        else if (P->MouseLook)
        {
                P->MouseLook = false;
                UiWindow_SetCursor(Window, UiCursorArrow);
        }
        if (P->Pitch > PLAYER_PITCH_LIMIT)
        {
                P->Pitch = PLAYER_PITCH_LIMIT;
        }
        if (P->Pitch < -PLAYER_PITCH_LIMIT)
        {
                P->Pitch = -PLAYER_PITCH_LIMIT;
        }
        P->Yaw -= PLAYER_TWO_PI * floorf((P->Yaw + PLAYER_PI) / PLAYER_TWO_PI); // wrapped into [-pi, pi)

        // Step the base speed on the [ and ] key edges.
        KeyNow = Ui_IsKeyDown(PlayerKeySpeedDown);
        if (KeyNow && !P->SpeedDownKey)
        {
                P->Speed *= 0.8f;
        }
        P->SpeedDownKey = KeyNow;
        KeyNow = Ui_IsKeyDown(PlayerKeySpeedUp);
        if (KeyNow && !P->SpeedUpKey)
        {
                P->Speed *= 1.25f;
        }
        P->SpeedUpKey = KeyNow;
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
        ForwardAxis = (Ui_IsKeyDown(PlayerKeyForward) ? 1.0f : 0.0f) - (Ui_IsKeyDown(PlayerKeyBackward) ? 1.0f : 0.0f);
        StrafeAxis = (Ui_IsKeyDown(PlayerKeyRight) ? 1.0f : 0.0f) - (Ui_IsKeyDown(PlayerKeyLeft) ? 1.0f : 0.0f);
        VerticalAxis = (Ui_IsKeyDown(PlayerKeyUp) ? 1.0f : 0.0f) - (Ui_IsKeyDown(PlayerKeyDown) ? 1.0f : 0.0f);
        Move[0] = Forward[0] * ForwardAxis + Right[0] * StrafeAxis;
        Move[1] = Forward[1] * ForwardAxis + VerticalAxis;
        Move[2] = Forward[2] * ForwardAxis + Right[2] * StrafeAxis;
        Length = sqrtf(Move[0] * Move[0] + Move[1] * Move[1] + Move[2] * Move[2]);
        if (Length > 1e-6f)
        {
                Speed = P->Speed;
                if (Ui_IsKeyDown(PlayerKeyShift))
                {
                        Speed *= P->SpeedMultiplier;
                }
                if (Ui_IsKeyDown(PlayerKeyControl))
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
        Out->FovYRadians = PLAYER_FOV_Y;
        Out->NearZ = PLAYER_NEAR_Z;
        Out->FarZ = PLAYER_FAR_Z;
}
