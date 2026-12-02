#pragma once

/*
	Central Time Module - the high-resolution clock, the clamped frame
	delta and the fixed-step accumulator

	Rules
	================================================================================
	- Call Time_Initialize() before the first use (it has no dependencies),
					from the main thread. Time_Shutdown() resets the frame clock and the
					accumulator; both are safe to call twice.
	- The stamp helpers (Time_NowSeconds, Time_MillisecondsBetween,
					Time_ElapsedMilliseconds) are pure counter math over the cached
					frequency: safe from every thread, including job threads. They
					return 0 before initialization.
	- The frame clock and the accumulator are main thread only: one
					Time_NewFrame call per frame, then the delta queries and the
					Time_Step / Time_StepAlpha calls of that frame.
	- The frame delta is clamped to Params.MaxDeltaSeconds (0.25 default): a
					hitch, a sleep or a breakpoint never teleports anything moving by
					the delta.
	- The accumulator never carries more than Params.MaxAccumulatorSeconds
					(0.25 default) into a frame: after a hitch at most that much fixed
					step work runs, the rest of the backlog is dropped instead of run
					later (no spiral of death).
	- Failures never crash: 0.0 / false / 0. The module is silent.

	Notes
	================================================================================
	- Time_Initialize caches the QueryPerformanceCounter frequency once; the
					stamps are seconds of the OS performance counter (an arbitrary
					monotonic epoch), not wall clock time.
	- The first Time_NewFrame after an initialize reports delta 0: there is no
					previous frame. Time_FrameCount counts the calls, the first one
					returns 1.
	- Time_Step(StepSeconds) drains the accumulator one step at a time
					("while (Time_Step(1.0f / 60.0f)) { ... }"); a non-positive or
					non-finite step drains the accumulator and returns false.
					Time_StepAlpha returns the interpolation fraction in [0, 1)
					between the last step and the next one for rendering.

	Build
	================================================================================
	- Part of the Kernel project (Kernel\Time\Time.c), built as the static
					Kernel.lib.
*/


#include "../Utils/Types.h"

typedef struct TimeParams
{
	F32 MaxDeltaSeconds; // frame delta clamp, 0 -> 0.25
	F32 MaxAccumulatorSeconds; // fixed-step backlog clamp, 0 -> 0.25
} TimeParams;

/* Cache the counter frequency and reset the frame clock. Returns false when
* the OS counter query fails. Calling it again while initialized returns true
* without touching the state. */
Bool Time_Initialize(const TimeParams* Params);

/* Reset the frame clock and the accumulator (safe to call twice). */
void Time_Shutdown();

Bool Time_IsInitialized();

// Stamps (safe from every thread, 0 before initialization)

/* High-resolution stamp in seconds of the OS performance counter. Pairs of
* stamps convert with the helpers below; do not mix them with other clocks. */
F64 Time_NowSeconds();

/* Milliseconds between two stamps (Start before End). */
F32 Time_MillisecondsBetween(F64 Start, F64 End);

/* Milliseconds from the stamp Start until now. */
F32 Time_ElapsedMilliseconds(F64 Start);

// Frame clock (main thread only)

/* Sample the clock, compute the clamped delta since the previous call and
* feed it into the accumulator. Call exactly once per frame. */
void Time_NewFrame();

/* Clamped delta seconds of the last Time_NewFrame (0 for the first frame and
* before initialization). */
F32 Time_FrameDelta();

/* Number of Time_NewFrame calls since the last (re)initialize. */
U32 Time_FrameCount();

// Fixed-step accumulator (main thread only)

/* Take one StepSeconds out of the accumulator: true while there is another
* step to run this frame, false when the accumulator is drained. */
Bool Time_Step(F32 StepSeconds);

/* Interpolation fraction in [0, 1) between the last taken step and the next
* one, for rendering between the two. */
F32 Time_StepAlpha(F32 StepSeconds);
