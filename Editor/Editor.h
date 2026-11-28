#pragma once

/*
        Editor.h - shared state of the Phosphor editor and the panel entry
        points. The editor is an application over the kernel modules, built
        the same way as the client: one window, one renderer output, one
        frame function that polls events, renders the open world and draws
        the editor UI through the renderer overlay.
*/

#include "../Kernel/Kernel.h"
#include "../Kernel/Memory/Memory.h"
#include "../Kernel/Shaders/Shaders.h"
#include "../Kernel/UI/UI.h"
#include "../Kernel/Renderer/Renderer.h"
#include "../Kernel/FileSystem/FileSystem.h"
#include "../Kernel/Map/Map.h"
#include "../Kernel/Map/Entities/MapEntities.h"
#include "../Kernel/Asset/Asset.h"
#include "../Kernel/Font/Font.h"
#include "../Kernel/Logging/Crash.h"

#include "EditorUI.h"

// Memory note: beside the kernel module allocators, the editor owns a few
// growable UI tables (the quad lists, the browser rows, the material copies
// and the map document) through plain malloc / realloc - they grow for the
// process lifetime and every one of them is freed by the matching shutdown
// path (EditorUi_Shutdown, EditorAssets_Shutdown, EditorMaterial_Shutdown,
// EditorMap_ShutdownDocument).

// Longest path the editor tracks.
#define EDITOR_MAX_PATH 264

// Entity selection sentinel.
#define EDITOR_NO_SELECTION 0xFFFFFFFFu

// The open world: what the viewport renders.
typedef struct EditorWorld
{
        Map* MapData; // NULL until something was opened
        C8 SourcePath[EDITOR_MAX_PATH]; // path it was loaded from
        C8 DisplayPath[EDITOR_MAX_PATH]; // short form for the status bar
        C8 EnginePath[EDITOR_MAX_PATH]; // the engine .pmap behind it (the material patch target)
        F32 Min[3];
        F32 Max[3];
        F32 Diagonal;
        U32 SelectedEntity; // EDITOR_NO_SELECTION when nothing is picked
        RendererLight Lights[RENDERER_MAX_LIGHTS]; // collected every frame
        U32 LightCount;
} EditorWorld;

/* Everything the editor frame touches. */
typedef struct EditorState
{
        UiWindow* Window;
        RendererOutput* Output;
        Bool Running;
        F32 Width; // client size in pixels
        F32 Height;
        EditorUi Ui;
        EditorWorld World;
        AssetJob* WorldJob; // the load / import in flight (NULL when idle)
        C8 WorldJobPath[EDITOR_MAX_PATH]; // what it is loading, for the status line
        F32 LastSeconds; // 0 until the first frame
        Bool ShowAssets; // View menu toggles
        Bool ShowInspector;
        F32 LeftPanelWidth; // draggable splitters
        F32 RightPanelWidth;
        C8 Status[128]; // one line the panels set, the status bar shows
        U32 Frame;
} EditorState;

// Editor.c

/* One whole editor frame: input, camera, world draw, UI build and flush.
 * PollEvents is false while the modal move / size callback runs the frame. */
void EditorFrame(EditorState* State, Bool PollEvents);

/* World management (EditorViewport.c). */

/* Start opening Path (.pmap or .gltf): the load / import runs on its own
 * thread and lands a few frames later (EditorViewport_PollOpen swaps it in).
 * Replaces any load still in flight. Returns false when the job could not
 * even start (the world state stays untouched and Status carries the
 * reason); the caller has nothing else to do either way. */
Bool EditorWorld_Open(EditorState* State, STR Path);

/* Reload the current world from its engine path (after a material patch). */
Bool EditorWorld_Reload(EditorState* State);

/* Close the open world (the viewport falls back to the empty grid space). */
void EditorWorld_Close(EditorState* State);

/* Rebuild the lights array of the open world from the map. */
void EditorWorld_CollectLights(EditorState* State);

// Panels (each draws into the editor UI and updates the state in place)

/* EditorViewport.c: the 3D preview (orbit camera, picking) and its strip. */
void EditorViewport_Panel(EditorState* State, EditorRect Bounds);

/* EditorViewport.c: swap in the finished world of a pending EditorWorld_Open
 * (a no-op when nothing is loading). Called once per frame. */
void EditorViewport_PollOpen(EditorState* State);

/* EditorViewport.c: the render state of the frame: the orbit camera with the
 * projection center shifted so the target sits in the middle of the visible
 * Viewport rect, the environment and the world draw. */
void EditorViewport_Camera(RendererCamera* Camera, EditorRect Viewport, F32 WindowWidth, F32 WindowHeight);
void EditorViewport_Environment(RendererEnvironment* Environment);
void EditorViewport_DrawWorld(EditorState* State, RendererCamera* Camera);

/* EditorAssets.c: the asset browser of the left panel. */
void EditorAssets_Panel(EditorState* State, EditorRect Bounds);

/* EditorAssets.c: browser lifetime (root = the working directory). */
void EditorAssets_Initialize(EditorState* State);
void EditorAssets_Shutdown(void);

/* EditorAssets.c: the full path of the file selected in the browser (""
 * when none); the material editor's texture picker reads it. */
STR EditorAssets_SelectedPath(void);

/* EditorAssets.c: the working directory at startup. The browser's selected
 * paths live under it, and stored map paths are made relative to it. */
STR EditorAssets_BasePath(void);

/* EditorMap.c: outliner plus the selected entity inspector. */
void EditorMap_OutlinerPanel(EditorState* State, EditorRect Bounds);

/* EditorMaterial.c: the material editor of the open world. */
void EditorMaterial_Panel(EditorState* State, EditorRect Bounds);

/* EditorMaterial.c: release the streamed thumbnails and the table. */
void EditorMaterial_Shutdown(void);

/* EditorMap.c: the editable map document (new maps, save .pmap). */
void EditorMap_DocumentPanel(EditorState* State, EditorRect Bounds);

/* EditorMap.c: shutdown of the document (frees the builder data). */
void EditorMap_ShutdownDocument(EditorState* State);
