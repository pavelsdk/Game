#pragma once

/*
        Central Scenes Module - the scene system on the glTF content pipeline:
        the engine always loads the main scene (main.gltf, the Blender-authored
        main menu) at startup, scenes switch asynchronously, and the logic tags
        of the active scene (Blender custom properties or Logic_ object names)
        fire built-in actions and the registered code callbacks

        Rules
        ================================================================================
        - Call the kernel module ladder through Gltf first (Memory, FileSystem,
                        Jobs, Renderer, Textures, Materials, Gltf), then Scenes_Initialize(),
                        from the main thread. Io_Initialize() must precede the first
                        Scenes_Update (the click picking reads the input state).
                        Scenes_Shutdown() before Gltf_Shutdown().
        - Scenes_Initialize always starts the asynchronous load of the main
                        scene (Params->MainScenePath, "main.gltf" by default, under
                        Params->RootPath); the completion (through
                        Jobs_RunCompletions, like every glTF load) activates it. A
                        missing or broken main scene leaves the engine without one - the
                        game keeps running, the caller observes it through
                        Scenes_GetInfo.
        - One scene is active; Scenes_Switch starts the asynchronous load of
                        another scene file (relative to the root) and activates it on
                        completion, destroying the previous one. One switch can be in
                        flight: a second call while pending returns false. A failed
                        switch keeps the current scene. The module is silent; observe
                        the state through Scenes_GetInfo.
        - Logic: a mesh node tagged in Blender (the "logic" custom property or
                        the "Logic_" / "Logic." object name prefix; see Gltf.h) becomes
                        a clickable hotspot of the active scene. A left click picks
                        the nearest hotspot under the cursor (a ray against the
                        instance bounds) and fires exactly one action: the built-in
                        "Quit" (Scenes_ShouldQuit turns true, the client exits), the
                        built-in "LoadScene" (the node's "scene" custom property is
                        the target, Scenes_Switch runs), or the callback registered
                        for that name by the game code. Unregistered names are ignored.
        - The whole module is main thread only. Scenes_Update needs the frame
                        camera (the scene's Blender camera or the caller's fallback) -
                        the picking ray must match the rendered view.
        - Failures never crash the process: functions return NULL / false / 0
                        and the module is silent. A click that hits nothing fires
                        nothing.

        Notes
        ================================================================================
        - Scenes_Switch resolves the path against the root directory the module
                        was initialized with (a bare file name lands in the root, a
                        subdirectory path keeps it); an empty root resolves against the
                        working directory, like the glTF image paths.
        - The frame flow: pick the frame camera (Scenes_GetCamera or the
                        fallback), Scenes_Update (the click picking), Scenes_GetSun /
                        Scenes_GetLights for the frame's environment,
                        RendererOutput_BeginFrame, Scenes_Draw, RendererOutput_EndFrame.
                        The sun and the lights pass straight from the glTF (see the
                        Gltf.h Notes for the mapping); without an active scene (or a
                        scene without them) the caller's own values stay.
        - A pending switch at Scenes_Shutdown dies with the glTF module's own
                        cleanup: its completion never fires and nothing leaks (the glTF
                        module owns that path).
        - The logic registry is a container array keyed by Hash_String64 with
                        the name verified against collisions, like the Io actions.
                        Registering an existing name replaces its callback.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Scenes\Scenes.c), built as the
                        static Kernel.lib.
*/


#include "../Gltf/Gltf.h"

// The scene paths kept by the module and the state it reports.
#define SCENES_PATH_CHARS 512
#define SCENES_INFO_CHARS 128
#define SCENES_LOGIC_CHARS 64

// The main scene file loaded at startup when Params->MainScenePath is NULL.
#define SCENES_MAIN_FILE "main.gltf"

typedef struct ScenesParams
{
        STR Name; // optional, copied into memory reports ("scenes" when NULL)
        STR RootPath; // optional, the directory of the main scene and every switch target (the executable's directory when NULL)
        STR MainScenePath; // optional, the main scene file relative to the root ("main.gltf" when NULL)
        Bool Mipmaps; // generate the mip chains of the scene textures
} ScenesParams;

/* Create the module's gp allocator and the logic registry, resolve the root
* and the main scene path, and start the asynchronous main scene load. Returns
* false when a required module is missing, the paths do not fit, or the
* allocator cannot be created. Calling it again while initialized returns true
* without touching the state. */
Bool Scenes_Initialize(const ScenesParams* Params);

/* Destroy the active scene, the logic registry and the module allocations.
* Safe to call twice. */
void Scenes_Shutdown();

Bool Scenes_IsInitialized();

// Logic

/* Runs when a registered logic name fires (on the main thread, inside
* Scenes_Update). */
typedef struct ScenesLogicEvent
{
        STR Name; // the fired logic name
        STR Scene; // the node's "scene" custom property ("" when it had none)
} ScenesLogicEvent;

typedef void (*ScenesLogicFn)(const ScenesLogicEvent* Event, void* UserData);

/* Register the callback of the logic Name (the same name replaces its
* callback and user data). Returns false before initialization, for a missing
* or too long name, a NULL callback, or when the registry cannot grow. */
Bool Scenes_RegisterLogic(STR Name, ScenesLogicFn Callback, void* UserData);

// The frame (main thread only)

typedef struct ScenesFrame
{
        UiWindow* Window; // required, the window the picking maps the cursor onto
        RendererOutput* Output; // required, the output of the frame
        RendererCamera Camera; // required, the frame camera (the scene camera or the caller's fallback)
} ScenesFrame;

/* Process the frame: run the click picking of the active scene's logic
* hotspots (see the Rules). Call after Jobs_RunCompletions so a finished
* switch is active first, with the camera the frame renders. NULL-safe. */
void Scenes_Update(const ScenesFrame* Frame);

/* Draw every instance of the active scene into the output (between
* RendererOutput_BeginFrame and RendererOutput_EndFrame). Returns false
* before initialization, for a NULL output, or when nothing was drawn. */
Bool Scenes_Draw(RendererOutput* Output);

// Switching

/* Start the asynchronous switch to the scene file (relative to the root; a
* bare name lands in the root). Returns false before initialization, for a
* missing path, or while another switch is pending; a load that fails later
* keeps the current scene. */
Bool Scenes_Switch(STR ScenePath);

/* Switch back to the main scene (the same rules as Scenes_Switch). */
Bool Scenes_SwitchToMain();

/* True once the built-in "Quit" logic fired; the client exits its loop. */
Bool Scenes_ShouldQuit();

// The active scene

/* The active scene's Blender camera. Returns false without an active scene
* or when it has no camera (the caller flies its own). */
Bool Scenes_GetCamera(RendererCamera* Out);

/* The active scene's directional light. Returns false without an active
* scene or a sun (the caller keeps its own environment). */
Bool Scenes_GetSun(F32 Direction[3], F32 Color[3]);

/* The active scene's point and spot lights; NULL and a zero count without an
* active scene or lights. The buffer stays valid until the scene switches. */
const RendererLight* Scenes_GetLights(U32* OutCount);

/* The module state for logging and the developer tools. */
typedef struct ScenesInfo
{
        C8 ActivePath[SCENES_INFO_CHARS]; // the active scene file relative to the root ("" when none)
        C8 PendingPath[SCENES_INFO_CHARS]; // the in-flight switch target ("" when none)
        Bool SwitchPending; // a switch is loading
        Bool MainFailed; // the main scene load completed without a scene (missing or broken)
        U32 InstanceCount; // instances of the active scene
        U32 TextureCount; // textures the active scene's materials loaded
        U32 FailedTextureCount; // referenced images of the active scene that failed to read or decode
        U64 StreamedTextureBytes; // estimated device bytes of the active scene's created textures
} ScenesInfo;

void Scenes_GetInfo(ScenesInfo* Out);
