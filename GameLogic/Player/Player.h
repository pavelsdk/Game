#pragma once

/*
        Player - the current player type: a free-fly spectator camera. Right
        handed, yaw around +Y (yaw 0 looks towards -Z), pitch clamped just
        under +/-90 degrees. The controls run through the Io module actions
        (WASD flies along the view basis, Q and E sink and rise, Shift
        multiplies the speed, Control divides it, [ and ] step the base speed)
        and the mouse look uses the Io grab mode: holding the right mouse
        button hides and recenters the cursor and reports window-center
        relative deltas. The tuning values come from the Settings module
        (Player_ApplySettings).
*/

#include "../GameLogic.h"

typedef struct PlayerParams
{
        F32 Position[3]; // spawn position, (0, 2, 8) when all zero
        F32 YawRadians; // spawn yaw, 0 looks towards -Z
        F32 PitchRadians; // spawn pitch, clamped with the runtime limit
        F32 FovYDegrees; // vertical field of view, 60 when zero, clamped to [1, 170]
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
        F32 FovYRadians;
        F32 Speed;
        F32 SpeedMultiplier;
        F32 SpeedDivisor;
        F32 MouseSensitivity;
} Player;

/* Reset P to the spawn state; zero Params fields fall back to the defaults
* documented on PlayerParams (NULL Params uses every default). Also registers
* the action binds and the settings entries (both idempotent). */
void Player_Reset(Player* P, const PlayerParams* Params);

/* Read the registered settings entries into P (Section "Player": FovYDegrees,
* MouseSensitivity, SpeedUnitsPerSecond, SpeedMultiplier, SpeedDivisor);
* out-of-range values keep the current ones. NULL-safe. */
void Player_ApplySettings(Player* P);

/* Poll the input through the Io module, update the view angles and fly the
* position by DeltaSeconds. NULL-safe. */
void Player_Update(Player* P, F32 DeltaSeconds);

/* Fill Out with the camera representing the player right now. */
void Player_GetCamera(const Player* P, RendererCamera* Out);
