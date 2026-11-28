/*
        EditorViewport.c - the 3D preview panel: the orbit camera, the world
        open / reload / close management and the click picking through
        Map_Raycast.
*/

#include "Editor.h"
#include "EditorIcons.h"

#include <stdio.h>
#include <math.h>
#include <string.h>

// Orbit camera of the viewport.
typedef struct EditorCamera
{
        F32 Target[3];
        F32 Distance;
        F32 Yaw; // radians around the world up axis
        F32 Pitch; // radians, clamped a hair under straight down / up
        Bool Dragging;
        Bool Panning;
        F32 LastX;
        F32 LastY;
        F32 Moved; // pixels accumulated by the current drag (a click picks)
} EditorCamera;

static EditorCamera GlobalCamera;

#define EDITOR_CAMERA_PITCH_LIMIT 1.5533f

// World management

void EditorWorld_CollectLights(EditorState* State)
{
        if (State->World.MapData == NULL)
        {
                State->World.LightCount = 0;
                return;
        }
        State->World.LightCount = Map_CollectLights(State->World.MapData, State->World.Lights, RENDERER_MAX_LIGHTS);
}

static void EditorWorldSetup(EditorState* State, Map* MapData, STR SourcePath)
{
        F32 Min[3];
        F32 Max[3];
        F32 Center[3];
        F32 Diagonal;

        State->World.MapData = MapData;
        snprintf(State->World.SourcePath, sizeof(State->World.SourcePath), "%s", SourcePath);
        snprintf(State->World.DisplayPath, sizeof(State->World.DisplayPath), "%s", FileSystem_PathFileName(SourcePath));
        Asset_GetCachePath(SourcePath, State->World.EnginePath, sizeof(State->World.EnginePath));
        Map_GetBounds(MapData, Min, Max);
        memcpy(State->World.Min, Min, sizeof(Min));
        memcpy(State->World.Max, Max, sizeof(Max));
        Diagonal = sqrtf((Max[0] - Min[0]) * (Max[0] - Min[0]) + (Max[1] - Min[1]) * (Max[1] - Min[1])
                + (Max[2] - Min[2]) * (Max[2] - Min[2]));
        State->World.Diagonal = Diagonal > 0.1f ? Diagonal : 10.0f;
        State->World.SelectedEntity = EDITOR_NO_SELECTION;
        Center[0] = (Min[0] + Max[0]) * 0.5f;
        Center[1] = (Min[1] + Max[1]) * 0.5f;
        Center[2] = (Min[2] + Max[2]) * 0.5f;
        EditorWorld_CollectLights(State);

        // frame the world: the camera looks at the center from a corner
        GlobalCamera.Target[0] = Center[0];
        GlobalCamera.Target[1] = Center[1];
        GlobalCamera.Target[2] = Center[2];
        GlobalCamera.Distance = State->World.Diagonal * 1.15f;
        GlobalCamera.Yaw = 0.72f;
        GlobalCamera.Pitch = 0.46f;
        snprintf(State->Status, sizeof(State->Status), "opened '%s': %u entities, %u meshes, %u materials",
                State->World.DisplayPath, Map_GetEntityCount(MapData), Map_GetMeshCount(MapData), Map_GetMaterialCount(MapData));
}

Bool EditorWorld_Open(EditorState* State, STR Path)
{
        U32 Format = Asset_GetFormat(Path);

        if (Format == AssetFormatUnknown)
        {
                snprintf(State->Status, sizeof(State->Status), "'%s' is not a supported asset", Path);
                return false;
        }
        if (State->WorldJob != NULL)
        {
                AssetJob_Discard(State->WorldJob); // a load still in flight is replaced
                State->WorldJob = NULL;
        }
        State->WorldJob = Asset_LoadAsync(Path);
        if (State->WorldJob == NULL)
        {
                snprintf(State->Status, sizeof(State->Status), "load failed: %s", Asset_GetLastError());
                return false;
        }
        snprintf(State->WorldJobPath, sizeof(State->WorldJobPath), "%s", Path);
        snprintf(State->Status, sizeof(State->Status), "loading '%s'...", FileSystem_PathFileName(Path));
        return true;
}

/* Swap the finished world of a pending open into the editor state. */

void EditorViewport_PollOpen(EditorState* State)
{
        Map* MapData;

        if (State->WorldJob == NULL || !AssetJob_IsComplete(State->WorldJob))
        {
                return;
        }
        MapData = AssetJob_Finalize(State->WorldJob);
        State->WorldJob = NULL;
        if (MapData == NULL)
        {
                snprintf(State->Status, sizeof(State->Status), "load failed: %s", Asset_GetLastError());
                return;
        }
        if (State->World.MapData != NULL)
        {
                Map_Destroy(State->World.MapData);
        }
        EditorWorldSetup(State, MapData, State->WorldJobPath);
}

Bool EditorWorld_Reload(EditorState* State)
{
        Map* MapData;

        if (State->World.MapData == NULL || State->World.EnginePath[0] == '\0')
        {
                return false;
        }
        MapData = Map_Load(State->World.EnginePath);
        if (MapData == NULL)
        {
                snprintf(State->Status, sizeof(State->Status), "reload failed: %s", Map_GetLastError());
                return false;
        }
        Map_Destroy(State->World.MapData);
        State->World.MapData = MapData;
        State->World.SelectedEntity = EDITOR_NO_SELECTION;
        EditorWorld_CollectLights(State);
        snprintf(State->Status, sizeof(State->Status), "reloaded '%s'", State->World.DisplayPath);
        return true;
}

void EditorWorld_Close(EditorState* State)
{
        if (State->World.MapData != NULL)
        {
                Map_Destroy(State->World.MapData);
        }
        memset(&State->World, 0, sizeof(State->World));
        State->World.SelectedEntity = EDITOR_NO_SELECTION;
        snprintf(State->Status, sizeof(State->Status), "world closed");
}

// Camera and picking

/* The camera eye of the current orbit state. */

static void EditorCameraEye(F32 Eye[3])
{
        F32 CosPitch = cosf(GlobalCamera.Pitch);

        Eye[0] = GlobalCamera.Target[0] + sinf(GlobalCamera.Yaw) * CosPitch * GlobalCamera.Distance;
        Eye[1] = GlobalCamera.Target[1] + sinf(GlobalCamera.Pitch) * GlobalCamera.Distance;
        Eye[2] = GlobalCamera.Target[2] - cosf(GlobalCamera.Yaw) * CosPitch * GlobalCamera.Distance;
}

/* Build the camera of the frame from the orbit state. */

static void EditorCameraBuild(RendererCamera* Camera)
{
        F32 Eye[3];

        EditorCameraEye(Eye);
        memset(Camera, 0, sizeof(*Camera));
        Camera->Position[0] = Eye[0];
        Camera->Position[1] = Eye[1];
        Camera->Position[2] = Eye[2];
        Camera->Target[0] = GlobalCamera.Target[0];
        Camera->Target[1] = GlobalCamera.Target[1];
        Camera->Target[2] = GlobalCamera.Target[2];
        Camera->FovYRadians = 1.04719755f;
        Camera->NearZ = 0.02f;
        Camera->FarZ = GlobalCamera.Distance * 6.0f + 100.0f;
        if (Camera->FarZ < 200.0f)
        {
                Camera->FarZ = 200.0f; // a closed-in camera still sees the far half of a huge world
        }
}

/* NDC offset that moves the projection center onto the middle of the
 * visible viewport: the world still renders across the whole window, but
 * the orbit target stops hiding behind the side panels. */

static void EditorCameraOffset(F32 Offset[2], EditorRect Viewport, F32 WindowWidth, F32 WindowHeight)
{
        if (WindowWidth <= 0.0f || WindowHeight <= 0.0f)
        {
                Offset[0] = 0.0f;
                Offset[1] = 0.0f;
                return;
        }
        Offset[0] = (Viewport.X + Viewport.Width * 0.5f) * 2.0f / WindowWidth - 1.0f;
        Offset[1] = (Viewport.Y + Viewport.Height * 0.5f) * 2.0f / WindowHeight - 1.0f;
}

/* Called from EditorFrame: the camera render state of the frame. */

void EditorViewport_Camera(RendererCamera* Camera, EditorRect Viewport, F32 WindowWidth, F32 WindowHeight)
{
        EditorCameraBuild(Camera);
        EditorCameraOffset(Camera->CenterOffset, Viewport, WindowWidth, WindowHeight);
}

/* World draw of the frame: the open map through the frustum culling pass. */

void EditorViewport_DrawWorld(EditorState* State, RendererCamera* Camera)
{
        if (State->World.MapData != NULL)
        {
                Map_DrawFrustum(State->World.MapData, State->Output, Camera);
        }
}

/* The sun and ambient of the preview. */

void EditorViewport_Environment(RendererEnvironment* Environment)
{
        memset(Environment, 0, sizeof(*Environment));
        Environment->SunDirection[0] = 0.42f;
        Environment->SunDirection[1] = -0.78f;
        Environment->SunDirection[2] = 0.46f;
        Environment->SunColor[0] = 0.28f;
        Environment->SunColor[1] = 0.27f;
        Environment->SunColor[2] = 0.24f;
        Environment->AmbientColor[0] = 0.055f;
        Environment->AmbientColor[1] = 0.06f;
        Environment->AmbientColor[2] = 0.075f;
        Environment->Exposure = 1.1f;
}

/* Pick an entity under the viewport pixel (Px, Py) of Bounds. */

static void EditorViewportPick(EditorState* State, EditorRect Bounds, F32 Px, F32 Py)
{
        RendererCamera Camera;
        I32 WindowWidth = 0;
        I32 WindowHeight = 0;
        F32 Offset[2];
        F32 Eye[3];
        F32 Forward[3];
        F32 Right[3];
        F32 Up[3];
        F32 Direction[3];
        F32 Length;
        F32 HalfH;
        F32 HalfW;
        MapRaycastHit Hit;

        if (State->World.MapData == NULL)
        {
                return;
        }
        // the ray must match the renderer's projection exactly: the full
        // window aspect (the world draws across it) plus the projection
        // center offset the frame camera uses, or every click lands in the
        // wrong place as soon as a panel is open
        UiWindow_GetFramebufferSize(State->Window, &WindowWidth, &WindowHeight);
        if (WindowWidth <= 0 || WindowHeight <= 0)
        {
                return;
        }
        EditorCameraBuild(&Camera);
        EditorCameraOffset(Offset, Bounds, (F32)WindowWidth, (F32)WindowHeight);
        EditorCameraEye(Eye);
        Forward[0] = GlobalCamera.Target[0] - Eye[0];
        Forward[1] = GlobalCamera.Target[1] - Eye[1];
        Forward[2] = GlobalCamera.Target[2] - Eye[2];
        Length = sqrtf(Forward[0] * Forward[0] + Forward[1] * Forward[1] + Forward[2] * Forward[2]);
        Forward[0] /= Length;
        Forward[1] /= Length;
        Forward[2] /= Length;
        // the renderer's screen right: cross(Forward, world up) = (-Fz, 0, Fx)
        Right[0] = -Forward[2];
        Right[1] = 0.0f;
        Right[2] = Forward[0];
        Length = sqrtf(Right[0] * Right[0] + Right[2] * Right[2]);
        if (Length < 0.000001f)
        {
                return;
        }
        Right[0] /= Length;
        Right[2] /= Length;
        Up[0] = Right[1] * Forward[2] - Right[2] * Forward[1];
        Up[1] = Right[2] * Forward[0] - Right[0] * Forward[2];
        Up[2] = Right[0] * Forward[1] - Right[1] * Forward[0]; // cross(Right, Forward) = screen up
        HalfH = tanf(Camera.FovYRadians * 0.5f);
        HalfW = HalfH * ((F32)WindowWidth / (F32)WindowHeight);
        {
                F32 Nx = Px / (F32)WindowWidth * 2.0f - 1.0f - Offset[0];
                F32 Ny = 1.0f - Py / (F32)WindowHeight * 2.0f + Offset[1];

                Direction[0] = Forward[0] + Right[0] * Nx * HalfW + Up[0] * Ny * HalfH;
                Direction[1] = Forward[1] + Right[1] * Nx * HalfW + Up[1] * Ny * HalfH;
                Direction[2] = Forward[2] + Right[2] * Nx * HalfW + Up[2] * Ny * HalfH;
        }
        if (Map_Raycast(State->World.MapData, Eye, Direction, Camera.FarZ, &Hit))
        {
                State->World.SelectedEntity = Hit.Entity;
        }
        else
        {
                State->World.SelectedEntity = EDITOR_NO_SELECTION;
        }
}

// The panel

void EditorViewport_Panel(EditorState* State, EditorRect Bounds)
{
        EditorUi* Ui = &State->Ui;
        EditorRect Strip;
        C8 Text[160];

        // no background quad: the viewport area shows the rendered world (the
        // strip and the empty-world hints draw on top of the composition)

        // the strip: world name, reload / close, the camera hint
        Strip = EditorRectCutTop(&Bounds, EDITOR_UI_TOOLBAR_HEIGHT - 6.0f);
        EditorUi_Rect(Ui, Strip, Ui->Theme.Panel);
        EditorUi_HLine(Ui, Strip.X, Strip.Y + Strip.Height - 1.0f, Strip.Width, Ui->Theme.Border);
        {
                EditorRect Row = EditorRectShrink(Strip, 4.0f);
                EditorRect Button;

                Button = EditorRectCutRight(&Row, 26.0f);
                if (EditorUi_IconButton(Ui, Button, EDITOR_ICON_CLOSE, "Close world"))
                {
                        EditorWorld_Close(State);
                }
                Button = EditorRectCutRight(&Row, 26.0f);
                if (EditorUi_IconButton(Ui, Button, EDITOR_ICON_REFRESH, "Reload world"))
                {
                        EditorWorld_Reload(State);
                }
                Button = EditorRectCutRight(&Row, 26.0f);
                if (EditorUi_IconButton(Ui, Button, EDITOR_ICON_FULLSCREEN, "Frame world"))
                {
                        if (State->World.MapData != NULL)
                        {
                                GlobalCamera.Target[0] = (State->World.Min[0] + State->World.Max[0]) * 0.5f;
                                GlobalCamera.Target[1] = (State->World.Min[1] + State->World.Max[1]) * 0.5f;
                                GlobalCamera.Target[2] = (State->World.Min[2] + State->World.Max[2]) * 0.5f;
                                GlobalCamera.Distance = State->World.Diagonal * 1.15f;
                                GlobalCamera.Yaw = 0.72f; // reframe to the opening view, not just the distance
                                GlobalCamera.Pitch = 0.46f;
                        }
                }
                if (State->World.MapData != NULL)
                {
                        snprintf(Text, sizeof(Text), "%s  -  %u entities", State->World.DisplayPath, Map_GetEntityCount(State->World.MapData));
                }
                else
                {
                        snprintf(Text, sizeof(Text), "no world open - pick a map in the asset browser");
                }
                EditorUi_Icon(Ui, Row.X + 6.0f, Row.Y + (Row.Height - 15.0f) * 0.5f, 15.0f, EDITOR_ICON_GLOBE, Ui->Theme.Accent);
                EditorUi_TextClipped(Ui, Row, Text, Ui->Fonts.Heading, Ui->Theme.Text);
        }

        // the viewport area: orbit with the left button, pan with the right
        // or middle, zoom with the wheel, click picks entities
        {
                Bool Over = EditorRectContains(Bounds, Ui->Input.MouseX, Ui->Input.MouseY);
                Bool Pressed = Ui->Input.MousePressed[0] || Ui->Input.MousePressed[1] || Ui->Input.MousePressed[2];
                Bool Released = Ui->Input.MouseReleased[0] || Ui->Input.MouseReleased[1] || Ui->Input.MouseReleased[2];

                if (Over && Ui->Input.Wheel != 0.0f && !GlobalCamera.Dragging && !Ui->Input.MouseDown[1] && !Ui->Input.MouseDown[2])
                {
                        F32 Scale = 1.0f - Ui->Input.Wheel * 0.12f;

                        if (Scale < 0.2f)
                        {
                                Scale = 0.2f;
                        }
                        GlobalCamera.Distance *= Scale;
                        if (GlobalCamera.Distance < 0.05f)
                        {
                                GlobalCamera.Distance = 0.05f;
                        }
                        Ui->Input.Wheel = 0.0f;
                }
                if (Over && Pressed && Ui->Active == 0)
                {
                        GlobalCamera.Dragging = true; // any button starts the drag, the right and middle ones pan
                        GlobalCamera.Panning = Ui->Input.MouseDown[1] || Ui->Input.MouseDown[2];
                        GlobalCamera.LastX = Ui->Input.MouseX;
                        GlobalCamera.LastY = Ui->Input.MouseY;
                        GlobalCamera.Moved = 0.0f;
                        Ui->Input.MousePressed[0] = false;
                        Ui->Input.MousePressed[1] = false;
                        Ui->Input.MousePressed[2] = false;
                        Ui->Active = 0x7137;
                        Ui->HotNext = 0x7137;
                }
                if (GlobalCamera.Dragging)
                {
                        F32 DX = Ui->Input.MouseX - GlobalCamera.LastX;
                        F32 DY = Ui->Input.MouseY - GlobalCamera.LastY;

                        GlobalCamera.LastX = Ui->Input.MouseX;
                        GlobalCamera.LastY = Ui->Input.MouseY;
                        GlobalCamera.Moved += fabsf(DX) + fabsf(DY);
                        if (GlobalCamera.Panning)
                        {
                                F32 CosPitch = cosf(GlobalCamera.Pitch);
                                F32 PanScale = GlobalCamera.Distance * 0.0016f;

                                GlobalCamera.Target[0] += (-cosf(GlobalCamera.Yaw) * DX - sinf(GlobalCamera.Yaw) * DY * CosPitch) * PanScale;
                                GlobalCamera.Target[1] += DY * sinf(GlobalCamera.Pitch) * PanScale;
                                GlobalCamera.Target[2] += (-sinf(GlobalCamera.Yaw) * DX + cosf(GlobalCamera.Yaw) * DY * CosPitch) * PanScale;
                        }
                        else
                        {
                                GlobalCamera.Yaw += DX * 0.008f;
                                GlobalCamera.Pitch -= DY * 0.008f;
                                if (GlobalCamera.Pitch > EDITOR_CAMERA_PITCH_LIMIT)
                                {
                                        GlobalCamera.Pitch = EDITOR_CAMERA_PITCH_LIMIT;
                                }
                                if (GlobalCamera.Pitch < -EDITOR_CAMERA_PITCH_LIMIT)
                                {
                                        GlobalCamera.Pitch = -EDITOR_CAMERA_PITCH_LIMIT;
                                }
                        }
                }
                if (Released && GlobalCamera.Dragging)
                {
                        GlobalCamera.Dragging = false;
                        if (Ui->Active == 0x7137)
                        {
                                Ui->Active = 0; // release the capture: every other widget works again
                        }
                        // a click (no drag) picks the entity under the cursor
                        if (GlobalCamera.Moved < 1.0f)
                        {
                                EditorViewportPick(State, Bounds, Ui->Input.MouseX, Ui->Input.MouseY);
                        }
                }
                if (State->World.MapData == NULL && Bounds.Width > 320.0f && Bounds.Height > 120.0f)
                {
                        F32 Width = EditorUi_TextWidth(Ui, "drag = orbit - right drag = pan - wheel = zoom", Ui->Fonts.Body);
                        F32 X = Bounds.X + (Bounds.Width - Width) * 0.5f;
                        F32 Y = Bounds.Y + Bounds.Height * 0.5f - 20.0f;

                        EditorUi_Icon(Ui, Bounds.X + Bounds.Width * 0.5f - 24.0f, Y - 64.0f, 48.0f, EDITOR_ICON_GLOBE, Ui->Theme.TextFaint);
                        EditorUi_Text(Ui, X, Y, "drag = orbit - right drag = pan - wheel = zoom", Ui->Fonts.Body, Ui->Theme.TextMuted);
                        EditorUi_Text(Ui, X, Y + 20.0f, "click = select entity - open a map from the asset browser", Ui->Fonts.Body, Ui->Theme.TextMuted);
                }
        }
}
