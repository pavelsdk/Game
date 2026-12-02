#pragma once

/*
        Player - the current player type: a free-fly spectator camera. Right
        handed, yaw around +Y (yaw 0 looks towards -Z), pitch clamped just
        under +/-90 degrees. WASD flies along the view basis, Q and E sink and
        rise, Shift multiplies the speed, Control divides it, [ and ] step the
        base speed, holding the right mouse button looks (the cursor is
        recentered every frame while held).
*/

#include "../GameLogic.h"

typedef struct PlayerParams
{
        F32 Position[3]; // spawn position, (0, 2, 8) when all zero
        F32 YawRadians; // spawn yaw, 0 looks towards -Z
        F32 PitchRadians; // spawn pitch, clamped with the runtime limit
        F32 SpeedUnitsPerSecond; // base fly speed, 10 when zero
        F32 SpeedMultiplier; // Shift speed multiplier, 4 when zero
        F32 SpeedDivisor; // Control speed divisor, 4 when zero
        F32 MouseSensitivity; // radians per pixel, 0.0025 when zero
} PlayerParams;

typedef struct Player
{
        F32 Position[3];
        F32 Yaw;
        F32 Pitch;
        F32 Speed;
        F32 SpeedMultiplier;
        F32 SpeedDivisor;
        F32 MouseSensitivity;
        Bool MouseLook; // the right mouse button is held
        Bool SpeedDownKey; // the previous frame's [ key state
        Bool SpeedUpKey; // the previous frame's ] key state
} Player;

/* Reset P to the spawn state; zero Params fields fall back to the defaults
* documented on PlayerParams (NULL Params uses every default). */
void Player_Reset(Player* P, const PlayerParams* Params);

/* Poll the input, update the view angles and fly the position by
* DeltaSeconds. NULL-safe. */
void Player_Update(Player* P, UiWindow* Window, F32 DeltaSeconds);

/* Fill Out with the camera representing the player right now. */
void Player_GetCamera(const Player* P, RendererCamera* Out);
