/*
        Time.c - the performance counter clock, the clamped frame delta and the
        fixed-step accumulator (see Time.h).
*/

#include "Time.h"

#include <math.h>
#include <string.h>
#include <windows.h>

#define TIME_MAX_DELTA_DEFAULT 0.25f
#define TIME_MAX_ACCUMULATOR_DEFAULT 0.25f

typedef struct TimeState
{
        Bool Initialized;
        I64 Frequency; // counter ticks per second, cached once
        F64 LastStamp; // seconds stamp of the previous NewFrame, 0 before the first
        F32 DeltaSeconds; // clamped delta of the last NewFrame
        F32 Accumulator; // fixed-step backlog in seconds
        F32 MaxDelta;
        F32 MaxAccumulator;
        U32 FrameCount;
} TimeState;

static TimeState GlobalTime;

static F64 TimeCounterToSeconds(I64 Counter)
{
        return (F64)Counter / (F64)GlobalTime.Frequency;
}

Bool Time_Initialize(const TimeParams* Params)
{
        TimeState* State = &GlobalTime;
        LARGE_INTEGER Frequency;

        if (State->Initialized)
        {
                return true;
        }
        if (QueryPerformanceFrequency(&Frequency) == 0 || Frequency.QuadPart <= 0)
        {
                return false;
        }
        memset(&GlobalTime, 0, sizeof(GlobalTime));
        State->Frequency = Frequency.QuadPart;
        State->MaxDelta = (Params != NULL && Params->MaxDeltaSeconds > 0.0f) ? Params->MaxDeltaSeconds : TIME_MAX_DELTA_DEFAULT;
        State->MaxAccumulator = (Params != NULL && Params->MaxAccumulatorSeconds > 0.0f) ? Params->MaxAccumulatorSeconds : TIME_MAX_ACCUMULATOR_DEFAULT;
        State->Initialized = true;
        return true;
}

void Time_Shutdown()
{
        memset(&GlobalTime, 0, sizeof(GlobalTime));
}

Bool Time_IsInitialized()
{
        return GlobalTime.Initialized;
}

F64 Time_NowSeconds()
{
        LARGE_INTEGER Counter;

        if (!GlobalTime.Initialized)
        {
                return 0.0;
        }
        QueryPerformanceCounter(&Counter);
        return TimeCounterToSeconds(Counter.QuadPart);
}

F32 Time_MillisecondsBetween(F64 Start, F64 End)
{
        F64 Seconds = End - Start;

        if (Seconds < 0.0)
        {
                return 0.0f;
        }
        return (F32)(Seconds * 1000.0);
}

F32 Time_ElapsedMilliseconds(F64 Start)
{
        return Time_MillisecondsBetween(Start, Time_NowSeconds());
}

void Time_NewFrame()
{
        TimeState* State = &GlobalTime;
        F64 Now;

        if (!State->Initialized)
        {
                return;
        }
        Now = Time_NowSeconds();
        if (State->FrameCount != 0)
        {
                F64 Seconds = Now - State->LastStamp;

                State->DeltaSeconds = Seconds >= 0.0 && Seconds <= (F64)State->MaxDelta ? (F32)Seconds : State->MaxDelta;
        }
        else
        {
                State->DeltaSeconds = 0.0f; // the first frame has no previous one
        }
        State->LastStamp = Now;
        State->FrameCount++;
        State->Accumulator += State->DeltaSeconds;
        if (State->Accumulator > State->MaxAccumulator)
        {
                State->Accumulator = State->MaxAccumulator; // drop the backlog, never run it late
        }
}

F32 Time_FrameDelta()
{
        return GlobalTime.DeltaSeconds;
}

U32 Time_FrameCount()
{
        return GlobalTime.FrameCount;
}

Bool Time_Step(F32 StepSeconds)
{
        TimeState* State = &GlobalTime;

        if (StepSeconds > 0.0f && StepSeconds < (F32)INFINITY)
        {
                if (State->Accumulator >= StepSeconds)
                {
                        State->Accumulator -= StepSeconds;
                        return true;
                }
                return false;
        }
        State->Accumulator = 0.0f;
        return false;
}

F32 Time_StepAlpha(F32 StepSeconds)
{
        F32 Alpha;

        if (StepSeconds <= 0.0f)
        {
                return 0.0f;
        }
        Alpha = GlobalTime.Accumulator / StepSeconds;
        if (Alpha < 0.0f)
        {
                return 0.0f;
        }
        if (Alpha >= 1.0f)
        {
                return 0.99999994f; // the largest F32 below 1
        }
        return Alpha;
}
