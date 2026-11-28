#include "../Kernel/Kernel.h"
#include "../Kernel/Memory/Memory.h"
#include "../Kernel/Shaders/Shaders.h"
#include "../Kernel/UI/UI.h"
#include "../Kernel/Renderer/Renderer.h"
#include "../Kernel/Logging/Crash.h"

#include <windows.h> // QueryPerformanceCounter of the client

#include <stdio.h>
#include <string.h>
#include <math.h>

// Sandbox checkerboard: N cells of S meters per side, two meshes by parity.
#define CLIENT_GRID_CELLS 48
#define CLIENT_GRID_CELL_SIZE 4.0f
#define CLIENT_GRID_QUADS (CLIENT_GRID_CELLS * CLIENT_GRID_CELLS / 2)
#define CLIENT_FOCUS_LIMIT 80.0f

// RTS camera limits: pitch above the ground plane and orbit distance.
#define CLIENT_PITCH_MIN 0.35f
#define CLIENT_PITCH_MAX 1.45f
#define CLIENT_DISTANCE_MIN 12.0f
#define CLIENT_DISTANCE_MAX 380.0f

#define CLIENT_FOV_Y 0.7853981f

typedef struct ClientState
{
	UiWindow* Window;
	RendererOutput* Output;
	RendererMesh* GroundDark;
	RendererMesh* GroundLight;
	RendererMesh* Station;
	RendererMesh* Tower;
	RendererMesh* Pillar;
	RendererMesh* ShipAmber;
	RendererMesh* ShipCyan;
	RendererStats Stats;
	F64 LastSeconds; // 0 until the first frame
	F32 Time; // animation clock, seconds
	F32 Focus[3]; // ground point the camera orbits
	F32 Yaw;
	F32 Pitch;
	F32 Distance;
	F32 WheelNotches; // wheel deltas of the frame, WHEEL_DELTA units
	I32 MouseX; // client mouse position of the previous frame
	I32 MouseY;
	Bool RightDown; // right button was down the previous frame (drag pan)
	Bool MiddleDown; // middle button was down the previous frame (drag rotate)
	Bool EscKeyDown; // ESC is edge detected against autorepeat
	Bool VKeyDown;
	Bool Vsync;
	U64 Frame;
	Bool Running;
} ClientState;

// Seconds on the high resolution clock.

static F64 ClientSeconds()
{
	LARGE_INTEGER Frequency;
	LARGE_INTEGER Counter;

	QueryPerformanceFrequency(&Frequency);
	QueryPerformanceCounter(&Counter);
	return (F64)Counter.QuadPart / (F64)Frequency.QuadPart;
}

// Column major scale * yaw * translation matrix (the renderer draw contract).

static void ClientTransform(F32* Out, F32 X, F32 Y, F32 Z, F32 ScaleX, F32 ScaleY, F32 ScaleZ, F32 Yaw)
{
	F32 Cos = cosf(Yaw);
	F32 Sin = sinf(Yaw);

	Out[0] = Cos * ScaleX;
	Out[1] = 0.0f;
	Out[2] = -Sin * ScaleX;
	Out[3] = 0.0f;
	Out[4] = 0.0f;
	Out[5] = ScaleY;
	Out[6] = 0.0f;
	Out[7] = 0.0f;
	Out[8] = Sin * ScaleZ;
	Out[9] = 0.0f;
	Out[10] = Cos * ScaleZ;
	Out[11] = 0.0f;
	Out[12] = X;
	Out[13] = Y;
	Out[14] = Z;
	Out[15] = 1.0f;
}

// Window events: the mouse wheel accumulates into the frame state (the event
// fires during Ui_PollEvents, before the camera update reads it).

static void ClientEvent(const UiEvent* Event)
{
	ClientState* State = (ClientState*)Event->UserData;

	if (State != NULL && Event->Type == UiEventMouseWheel)
	{
		State->WheelNotches += (F32)Event->WheelDelta / 120.0f;
	}
}

// The RTS camera: WASD / arrows pan relative to the view, Q / E and the
// middle drag rotate and tilt, the wheel zooms onto the focus, the right
// drag grabs the ground under the cursor.

static void ClientUpdateCamera(ClientState* State, F32 Delta)
{
	F32 Forward[3]; // flat view direction, camera towards focus
	F32 Right[3];
	F32 Speed;
	F32 WorldPerPixel;
	I32 WindowHeight;
	I32 MouseX;
	I32 MouseY;
	Bool MiddleNow;
	Bool RightNow;

	Forward[0] = -sinf(State->Yaw);
	Forward[1] = 0.0f;
	Forward[2] = -cosf(State->Yaw);
	Right[0] = cosf(State->Yaw);
	Right[1] = 0.0f;
	Right[2] = -sinf(State->Yaw);
	Speed = State->Distance * (Ui_IsKeyDown(0x10) ? 2.5f : 0.9f); // Shift sprints
	if (Ui_IsKeyDown(0x57) || Ui_IsKeyDown(0x26)) // W, Up
	{
		State->Focus[0] += Forward[0] * Speed * Delta;
		State->Focus[2] += Forward[2] * Speed * Delta;
	}
	if (Ui_IsKeyDown(0x53) || Ui_IsKeyDown(0x28)) // S, Down
	{
		State->Focus[0] -= Forward[0] * Speed * Delta;
		State->Focus[2] -= Forward[2] * Speed * Delta;
	}
	if (Ui_IsKeyDown(0x44) || Ui_IsKeyDown(0x27)) // D, Right
	{
		State->Focus[0] += Right[0] * Speed * Delta;
		State->Focus[2] += Right[2] * Speed * Delta;
	}
	if (Ui_IsKeyDown(0x41) || Ui_IsKeyDown(0x25)) // A, Left
	{
		State->Focus[0] -= Right[0] * Speed * Delta;
		State->Focus[2] -= Right[2] * Speed * Delta;
	}
	if (Ui_IsKeyDown(0x51)) // Q
	{
		State->Yaw -= 1.6f * Delta;
	}
	if (Ui_IsKeyDown(0x45)) // E
	{
		State->Yaw += 1.6f * Delta;
	}

	MiddleNow = Ui_IsMouseDown(0x04);
	RightNow = Ui_IsMouseDown(0x02);
	UiWindow_GetMousePosition(State->Window, &MouseX, &MouseY);
	if (MiddleNow && State->MiddleDown)
	{
		State->Yaw += (F32)(MouseX - State->MouseX) * 0.005f;
		State->Pitch += (F32)(MouseY - State->MouseY) * 0.005f;
	}
	if (RightNow && State->RightDown)
	{
		UiWindow_GetSize(State->Window, NULL, &WindowHeight);
		WorldPerPixel = 2.0f * State->Distance * tanf(CLIENT_FOV_Y * 0.5f) / (WindowHeight > 0 ? (F32)WindowHeight : 1.0f);
		State->Focus[0] -= Right[0] * (F32)(MouseX - State->MouseX) * WorldPerPixel;
		State->Focus[2] -= Right[2] * (F32)(MouseX - State->MouseX) * WorldPerPixel;
		State->Focus[0] -= Forward[0] * (F32)(MouseY - State->MouseY) * WorldPerPixel;
		State->Focus[2] -= Forward[2] * (F32)(MouseY - State->MouseY) * WorldPerPixel;
	}
	State->MiddleDown = MiddleNow;
	State->RightDown = RightNow;
	State->MouseX = MouseX;
	State->MouseY = MouseY;

	if (State->WheelNotches != 0.0f)
	{
		State->Distance *= powf(0.85f, State->WheelNotches);
		State->WheelNotches = 0.0f;
	}

	if (State->Pitch < CLIENT_PITCH_MIN)
	{
		State->Pitch = CLIENT_PITCH_MIN;
	}
	if (State->Pitch > CLIENT_PITCH_MAX)
	{
		State->Pitch = CLIENT_PITCH_MAX;
	}
	if (State->Distance < CLIENT_DISTANCE_MIN)
	{
		State->Distance = CLIENT_DISTANCE_MIN;
	}
	if (State->Distance > CLIENT_DISTANCE_MAX)
	{
		State->Distance = CLIENT_DISTANCE_MAX;
	}
	State->Focus[0] = State->Focus[0] < -CLIENT_FOCUS_LIMIT ? -CLIENT_FOCUS_LIMIT : State->Focus[0];
	State->Focus[0] = State->Focus[0] > CLIENT_FOCUS_LIMIT ? CLIENT_FOCUS_LIMIT : State->Focus[0];
	State->Focus[1] = 0.0f;
	State->Focus[2] = State->Focus[2] < -CLIENT_FOCUS_LIMIT ? -CLIENT_FOCUS_LIMIT : State->Focus[2];
	State->Focus[2] = State->Focus[2] > CLIENT_FOCUS_LIMIT ? CLIENT_FOCUS_LIMIT : State->Focus[2];
}

/* One frame: input, camera, lights, draw and stats. PollEvents is false
* when the modal move / size callback runs the frame (the modal loop owns the
* message pump for the duration). */

static void ClientFrame(ClientState* State, Bool PollEvents)
{
	RendererCamera Camera;
	RendererEnvironment Environment;
	RendererLight Lights[3];
	F32 Transform[16];
	C8 Mark[32];
	Bool KeyNow;
	F64 Now;
	F32 Delta;
	F32 Orbit;
	U32 I;

	if (PollEvents)
	{
		Ui_PollEvents();
	}
	if (UiWindow_ShouldClose(State->Window) || Ui_ShouldQuit())
	{
		State->Running = false;
	}
	KeyNow = Ui_IsKeyDown(0x1B); // ESC quits
	if (KeyNow && !State->EscKeyDown)
	{
		State->Running = false;
	}
	State->EscKeyDown = KeyNow;

	// V toggles vsync at runtime (edge detected against autorepeat)
	KeyNow = Ui_IsKeyDown(0x56);
	if (KeyNow && !State->VKeyDown)
	{
		State->Vsync = !State->Vsync;
		if (RendererOutput_SetVsync(State->Output, State->Vsync))
		{
			printf("vsync %s\n", State->Vsync ? "on (FIFO)" : "off (mailbox / immediate)");
		}
		else
		{
			State->Vsync = !State->Vsync; // the switch failed: keep the state truthful
		}
	}
	State->VKeyDown = KeyNow;

	Now = ClientSeconds();
	Delta = State->LastSeconds > 0.0 ? (F32)(Now - State->LastSeconds) : 0.0f;
	if (Delta > 0.1f || Delta < 0.0f)
	{
		Delta = 0.1f; // a modal drag, a debug break or a lost clock must not jump the camera
	}
	State->LastSeconds = Now;
	State->Time += Delta;

	ClientUpdateCamera(State, Delta);

	memset(&Camera, 0, sizeof(Camera)); // CenterOffset stays 0: the view axis sits on the window center
	Camera.Position[0] = State->Focus[0] + sinf(State->Yaw) * cosf(State->Pitch) * State->Distance;
	Camera.Position[1] = State->Focus[1] + sinf(State->Pitch) * State->Distance;
	Camera.Position[2] = State->Focus[2] + cosf(State->Yaw) * cosf(State->Pitch) * State->Distance;
	Camera.Target[0] = State->Focus[0];
	Camera.Target[1] = State->Focus[1];
	Camera.Target[2] = State->Focus[2];
	Camera.FovYRadians = CLIENT_FOV_Y;
	Camera.NearZ = 0.5f;
	Camera.FarZ = 3000.0f;

	Environment.SunDirection[0] = 0.35f;
	Environment.SunDirection[1] = -0.82f;
	Environment.SunDirection[2] = 0.4f;
	Environment.SunColor[0] = 0.35f;
	Environment.SunColor[1] = 0.38f;
	Environment.SunColor[2] = 0.45f;
	Environment.AmbientColor[0] = 0.05f;
	Environment.AmbientColor[1] = 0.055f;
	Environment.AmbientColor[2] = 0.07f;
	Environment.Exposure = 1.1f;

	// three patrol lights orbiting the field, one per fleet color plus white
	for (I = 0; I < 3; ++I)
	{
		Orbit = State->Time * (0.25f + 0.06f * (F32)I) + (F32)I * 2.1f;
		Lights[I].Position[0] = cosf(Orbit) * 42.0f;
		Lights[I].Position[1] = 14.0f + sinf(Orbit * 0.7f) * 6.0f;
		Lights[I].Position[2] = sinf(Orbit) * 42.0f;
		Lights[I].Color[0] = I == 0 ? 0.95f : (I == 1 ? 0.12f : 0.9f);
		Lights[I].Color[1] = I == 0 ? 0.55f : (I == 1 ? 0.6f : 0.9f);
		Lights[I].Color[2] = I == 0 ? 0.12f : (I == 1 ? 0.95f : 0.9f);
		Lights[I].Intensity = 3.0f;
		Lights[I].Radius = 40.0f;
	}

	if (RendererOutput_BeginFrame(State->Output, &Camera, &Environment, Lights, 3))
	{
		ClientTransform(Transform, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.0f);
		RendererOutput_DrawMesh(State->Output, State->GroundDark, Transform);
		RendererOutput_DrawMesh(State->Output, State->GroundLight, Transform);

		ClientTransform(Transform, 0.0f, 1.5f, 0.0f, 8.0f, 3.0f, 8.0f, 0.0f);
		RendererOutput_DrawMesh(State->Output, State->Station, Transform);
		ClientTransform(Transform, 0.0f, 6.0f, 0.0f, 3.0f, 6.0f, 3.0f, 0.7853981f);
		RendererOutput_DrawMesh(State->Output, State->Tower, Transform);

		for (I = 0; I < 8; ++I)
		{
			F32 Angle = (F32)I * 0.7853981f;
			F32 PillarY = (4.0f + (F32)(I % 3) * 1.5f) * 0.5f;

			ClientTransform(Transform, cosf(Angle) * 20.0f, PillarY, sinf(Angle) * 20.0f, 2.0f, 4.0f + (F32)(I % 3) * 1.5f, 2.0f, Angle);
			RendererOutput_DrawMesh(State->Output, State->Pillar, Transform);
		}

		// two formations of twelve ships facing each other, gently bobbing
		for (I = 0; I < 12; ++I)
		{
			F32 Row = (F32)(I / 4);
			F32 Column = (F32)(I % 4);
			F32 Bob = sinf(State->Time * 1.3f + (F32)I * 0.7f) * 0.35f;

			ClientTransform(Transform, -45.0f - Row * 4.0f, 1.0f + Bob, 10.0f - 6.0f + Column * 4.0f, 1.5f, 1.0f, 2.5f, 1.5707963f);
			RendererOutput_DrawMesh(State->Output, State->ShipAmber, Transform);
			ClientTransform(Transform, 45.0f + Row * 4.0f, 1.0f + Bob, -10.0f + 6.0f - Column * 4.0f, 1.5f, 1.0f, 2.5f, 1.5707963f);
			RendererOutput_DrawMesh(State->Output, State->ShipCyan, Transform);
		}

		if (!RendererOutput_EndFrame(State->Output))
		{
			State->Running = false;
		}
	}

	if ((State->Frame % 120) == 0 && RendererOutput_GetStats(State->Output, &State->Stats))
	{
		printf("frame %llu: cpu %.2f ms (avg %.2f, fence wait %.2f, acquire wait %.2f), gpu %.2f ms (avg %.2f): gbuffer %.2f, binning %.2f, lighting %.2f, composition %.2f; %u draws, %u lights, %u clusters %ux%u\n",
			(unsigned long long)State->Stats.FrameCount, State->Stats.LastCpuFrameMs, State->Stats.SmoothedCpuFrameMs,
			State->Stats.LastCpuFenceWaitMs, State->Stats.LastCpuAcquireWaitMs,
			State->Stats.LastGpuFrameMs, State->Stats.SmoothedGpuFrameMs, State->Stats.GpuGBufferMs, State->Stats.GpuBinningMs,
			State->Stats.GpuLightingMs, State->Stats.GpuCompositionMs, State->Stats.DrawCalls,
			State->Stats.LightCount, State->Stats.ClusterCount, State->Stats.Width, State->Stats.Height);
	}
	if ((State->Frame % 300) == 0)
	{
		snprintf(Mark, sizeof(Mark), "frame %llu", (unsigned long long)State->Frame);
		Crash_Mark(Mark);
	}
	++State->Frame;
}

// Frame callback of the modal move / size loop: the main loop is blocked
// inside Ui_PollEvents for the whole drag, so rendering continues from here.

static void ClientModalFrame(void* UserData)
{
	ClientFrame((ClientState*)UserData, false);
}

// Sandbox meshes: a parity split checkerboard ground plus a unit cube the
// props reuse through per draw transforms.

static RendererMesh* ClientBuildGround(U32 Parity)
{
	static RendererVertex Vertices[CLIENT_GRID_QUADS * 4];
	static U32 Indices[CLIENT_GRID_QUADS * 6];
	RendererMeshParams Params;
	U32 VertexCount = 0;
	U32 IndexCount = 0;
	U32 CellX;
	U32 CellZ;

	for (CellX = 0; CellX < CLIENT_GRID_CELLS; ++CellX)
	{
		for (CellZ = 0; CellZ < CLIENT_GRID_CELLS; ++CellZ)
		{
			F32 X0 = ((F32)CellX - CLIENT_GRID_CELLS * 0.5f) * CLIENT_GRID_CELL_SIZE;
			F32 Z0 = ((F32)CellZ - CLIENT_GRID_CELLS * 0.5f) * CLIENT_GRID_CELL_SIZE;
			F32 X1 = X0 + CLIENT_GRID_CELL_SIZE;
			F32 Z1 = Z0 + CLIENT_GRID_CELL_SIZE;

			if (((CellX + CellZ) & 1) != Parity)
			{
				continue;
			}
			Vertices[VertexCount].Position[0] = X0;
			Vertices[VertexCount].Position[1] = 0.0f;
			Vertices[VertexCount].Position[2] = Z0;
			Vertices[VertexCount].Normal[0] = 0.0f;
			Vertices[VertexCount].Normal[1] = 1.0f;
			Vertices[VertexCount].Normal[2] = 0.0f;
			Vertices[VertexCount].Uv[0] = 0.0f;
			Vertices[VertexCount].Uv[1] = 0.0f;
			++VertexCount;
			Vertices[VertexCount].Position[0] = X0;
			Vertices[VertexCount].Position[1] = 0.0f;
			Vertices[VertexCount].Position[2] = Z1;
			Vertices[VertexCount].Normal[0] = 0.0f;
			Vertices[VertexCount].Normal[1] = 1.0f;
			Vertices[VertexCount].Normal[2] = 0.0f;
			Vertices[VertexCount].Uv[0] = 0.0f;
			Vertices[VertexCount].Uv[1] = 1.0f;
			++VertexCount;
			Vertices[VertexCount].Position[0] = X1;
			Vertices[VertexCount].Position[1] = 0.0f;
			Vertices[VertexCount].Position[2] = Z1;
			Vertices[VertexCount].Normal[0] = 0.0f;
			Vertices[VertexCount].Normal[1] = 1.0f;
			Vertices[VertexCount].Normal[2] = 0.0f;
			Vertices[VertexCount].Uv[0] = 1.0f;
			Vertices[VertexCount].Uv[1] = 1.0f;
			++VertexCount;
			Vertices[VertexCount].Position[0] = X1;
			Vertices[VertexCount].Position[1] = 0.0f;
			Vertices[VertexCount].Position[2] = Z0;
			Vertices[VertexCount].Normal[0] = 0.0f;
			Vertices[VertexCount].Normal[1] = 1.0f;
			Vertices[VertexCount].Normal[2] = 0.0f;
			Vertices[VertexCount].Uv[0] = 1.0f;
			Vertices[VertexCount].Uv[1] = 0.0f;
			++VertexCount;
			Indices[IndexCount++] = VertexCount - 4;
			Indices[IndexCount++] = VertexCount - 3;
			Indices[IndexCount++] = VertexCount - 2;
			Indices[IndexCount++] = VertexCount - 4;
			Indices[IndexCount++] = VertexCount - 2;
			Indices[IndexCount++] = VertexCount - 1;
		}
	}
	memset(&Params, 0, sizeof(Params));
	Params.Vertices = Vertices;
	Params.VertexCount = VertexCount;
	Params.Indices = Indices;
	Params.IndexCount = IndexCount;
	Params.Roughness = 0.9f;
	if (Parity == 0)
	{
		Params.BaseColor[0] = 0.055f;
		Params.BaseColor[1] = 0.06f;
		Params.BaseColor[2] = 0.075f;
	}
	else
	{
		Params.BaseColor[0] = 0.085f;
		Params.BaseColor[1] = 0.09f;
		Params.BaseColor[2] = 0.11f;
	}
	return RendererMesh_Create(&Params);
}

static RendererMesh* ClientBuildCube(const F32 BaseColor[3], F32 Roughness, F32 Metallic)
{
	// six faces, four CCW corners each (viewed from outside), then two triangles
	static const F32 Faces[6][4][3] = {
		{ { 0.5f, -0.5f, 0.5f }, { 0.5f, -0.5f, -0.5f }, { 0.5f, 0.5f, -0.5f }, { 0.5f, 0.5f, 0.5f } },
		{ { -0.5f, -0.5f, -0.5f }, { -0.5f, -0.5f, 0.5f }, { -0.5f, 0.5f, 0.5f }, { -0.5f, 0.5f, -0.5f } },
		{ { -0.5f, 0.5f, 0.5f }, { 0.5f, 0.5f, 0.5f }, { 0.5f, 0.5f, -0.5f }, { -0.5f, 0.5f, -0.5f } },
		{ { -0.5f, -0.5f, -0.5f }, { 0.5f, -0.5f, -0.5f }, { 0.5f, -0.5f, 0.5f }, { -0.5f, -0.5f, 0.5f } },
		{ { -0.5f, -0.5f, 0.5f }, { 0.5f, -0.5f, 0.5f }, { 0.5f, 0.5f, 0.5f }, { -0.5f, 0.5f, 0.5f } },
		{ { 0.5f, -0.5f, -0.5f }, { -0.5f, -0.5f, -0.5f }, { -0.5f, 0.5f, -0.5f }, { 0.5f, 0.5f, -0.5f } }
	};
	static const F32 Normals[6][3] = {
		{ 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f },
		{ 0.0f, -1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -1.0f }
	};
	static const F32 CornerUv[4][2] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
	static RendererVertex Vertices[24];
	static U32 Indices[36];
	RendererMeshParams Params;
	U32 Face;
	U32 Corner;

	for (Face = 0; Face < 6; ++Face)
	{
		for (Corner = 0; Corner < 4; ++Corner)
		{
			Vertices[Face * 4 + Corner].Position[0] = Faces[Face][Corner][0];
			Vertices[Face * 4 + Corner].Position[1] = Faces[Face][Corner][1];
			Vertices[Face * 4 + Corner].Position[2] = Faces[Face][Corner][2];
			Vertices[Face * 4 + Corner].Normal[0] = Normals[Face][0];
			Vertices[Face * 4 + Corner].Normal[1] = Normals[Face][1];
			Vertices[Face * 4 + Corner].Normal[2] = Normals[Face][2];
			Vertices[Face * 4 + Corner].Uv[0] = CornerUv[Corner][0];
			Vertices[Face * 4 + Corner].Uv[1] = CornerUv[Corner][1];
		}
		Indices[Face * 6 + 0] = Face * 4 + 0;
		Indices[Face * 6 + 1] = Face * 4 + 1;
		Indices[Face * 6 + 2] = Face * 4 + 2;
		Indices[Face * 6 + 3] = Face * 4 + 0;
		Indices[Face * 6 + 4] = Face * 4 + 2;
		Indices[Face * 6 + 5] = Face * 4 + 3;
	}
	memset(&Params, 0, sizeof(Params));
	Params.Vertices = Vertices;
	Params.VertexCount = 24;
	Params.Indices = Indices;
	Params.IndexCount = 36;
	Params.BaseColor[0] = BaseColor[0];
	Params.BaseColor[1] = BaseColor[1];
	Params.BaseColor[2] = BaseColor[2];
	Params.Roughness = Roughness;
	Params.Metallic = Metallic;
	return RendererMesh_Create(&Params);
}

// Every module shutdown in reverse dependency order; each call is safe twice,
// so the same helper serves the failure paths and the clean exit.

static void ClientShutdownModules()
{
	Renderer_Shutdown();
	Ui_Shutdown();
	Shaders_Shutdown();
	Crash_Shutdown();
	Memory_Shutdown();
}

int main(int ArgCount, C8** Arguments)
{
	MemoryInitParams MemoryParams;
	CrashParams CrashArguments;
	UiParams UiArguments;
	RendererParams RendererArguments;
	UiWindowParams WindowParams;
	RendererOutputParams OutputParams;
	RendererAdapter Adapter;
	const F32 StationColor[3] = { 0.75f, 0.76f, 0.8f };
	const F32 PillarColor[3] = { 0.45f, 0.47f, 0.52f };
	const F32 AmberColor[3] = { 0.95f, 0.55f, 0.12f };
	const F32 CyanColor[3] = { 0.12f, 0.6f, 0.95f };
	ClientState State;
	UiWindow* Window;
	RendererOutput* Output;

	(void)ArgCount;
	(void)Arguments;
	printf("kernel version is %s\n", Kernel_GetVersion());

	memset(&MemoryParams, 0, sizeof(MemoryParams));
	if (!Memory_Initialize(&MemoryParams))
	{
		printf("memory module failed to initialize\n");
		return 1;
	}
	memset(&CrashArguments, 0, sizeof(CrashArguments));
	if (!Crash_Initialize(&CrashArguments))
	{
		printf("crash module failed to initialize\n");
		Memory_Shutdown();
		return 1;
	}
	Crash_Mark("engine startup");
	if (!Shaders_Initialize())
	{
		printf("shaders module failed to initialize: %s\n", Shaders_GetLastError());
		ClientShutdownModules();
		return 1;
	}
	Crash_Mark("shaders module initialized");
	memset(&UiArguments, 0, sizeof(UiArguments));
	if (!Ui_Initialize(&UiArguments))
	{
		printf("ui module failed to initialize\n");
		ClientShutdownModules();
		return 1;
	}
	Crash_Mark("ui module initialized");
	memset(&RendererArguments, 0, sizeof(RendererArguments));
	RendererArguments.Debug = true;
	if (!Renderer_Initialize(&RendererArguments))
	{
		printf("renderer module failed to initialize: %s\n", Renderer_GetLastError());
		ClientShutdownModules();
		return 1;
	}
	memset(&Adapter, 0, sizeof(Adapter));
	Renderer_GetAdapter(&Adapter);
	printf("renderer adapter: %s\n", Adapter.Name);
	Crash_Mark("renderer module initialized");

	memset(&WindowParams, 0, sizeof(WindowParams));
	WindowParams.Title = "Phosphor - RTS Sandbox";
	WindowParams.Width = 1600;
	WindowParams.Height = 900;
	WindowParams.Flags = UiWindowFlagResizable | UiWindowFlagMaximizeButton;
	Window = UiWindow_Create(&WindowParams);
	if (Window == NULL)
	{
		printf("window creation failed\n");
		ClientShutdownModules();
		return 1;
	}
	Crash_Mark("window created");

	memset(&OutputParams, 0, sizeof(OutputParams));
	OutputParams.Window = Window;
	OutputParams.FramesInFlight = 2;
	OutputParams.Vsync = true;
	Output = RendererOutput_Create(&OutputParams);
	if (Output == NULL)
	{
		printf("renderer output creation failed\n");
		UiWindow_Destroy(Window);
		ClientShutdownModules();
		return 1;
	}
	Crash_Mark("renderer output created");

	memset(&State, 0, sizeof(State));
	State.Window = Window;
	State.Output = Output;
	State.GroundDark = ClientBuildGround(0);
	State.GroundLight = ClientBuildGround(1);
	State.Station = ClientBuildCube(StationColor, 0.4f, 0.35f);
	State.Tower = ClientBuildCube(StationColor, 0.4f, 0.35f);
	State.Pillar = ClientBuildCube(PillarColor, 0.7f, 0.2f);
	State.ShipAmber = ClientBuildCube(AmberColor, 0.5f, 0.1f);
	State.ShipCyan = ClientBuildCube(CyanColor, 0.5f, 0.1f);
	if (State.GroundDark == NULL || State.GroundLight == NULL || State.Station == NULL || State.Tower == NULL || State.Pillar == NULL || State.ShipAmber == NULL || State.ShipCyan == NULL)
	{
		printf("sandbox mesh creation failed\n");
		RendererOutput_Destroy(Output);
		UiWindow_Destroy(Window);
		ClientShutdownModules();
		return 1;
	}
	State.Focus[0] = 0.0f;
	State.Focus[1] = 0.0f;
	State.Focus[2] = 0.0f;
	State.Yaw = 0.6f;
	State.Pitch = 0.95f;
	State.Distance = 110.0f;
	State.Running = true;
	State.Vsync = true;
	printf("sandbox: %ux%u checker ground, station, pillars, two fleets, three patrol lights\n",
		CLIENT_GRID_CELLS, CLIENT_GRID_CELLS);
	printf("controls: WASD / arrows = pan, Q/E or middle drag = rotate, wheel = zoom, right drag = grab pan\n");
	printf("Shift = sprint pan, V = vsync, ESC = quit\n");

	UiWindow_SetEventCallback(Window, ClientEvent);
	UiWindow_SetUserData(Window, &State);

	// keep rendering while the window is dragged or resized
	Ui_SetFrameCallback(ClientModalFrame, &State);

	while (State.Running)
	{
		ClientFrame(&State, true);
	}

	Ui_SetFrameCallback(NULL, NULL);
	Crash_Mark("engine shutdown");
	RendererOutput_Destroy(Output);
	UiWindow_Destroy(Window);
	ClientShutdownModules();
	return 0;
}
