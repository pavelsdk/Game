/*
        Scenes.c - the scene system on the glTF content pipeline (see Scenes.h).
*/

#include "Scenes.h"

#include "../Hash/Hash.h"
#include "../Containers/Containers.h"
#include "../Utils/Utils.h"
#include "../Utils/Math.h"
#include "../FileSystem/FileSystem.h"
#include "../IO/IO.h"

#include <string.h>
#include <math.h>

enum
{
        ScenesMouseLeft = 0x01 // VK_LBUTTON, the logic hotspot trigger
};

typedef struct ScenesLogicRecord
{
        C8 Name[SCENES_LOGIC_CHARS];
        U64 NameHash;
        ScenesLogicFn Callback;
        void* UserData;
} ScenesLogicRecord;

typedef struct ScenesState
{
        Bool Initialized;
        MemoryGp* Gp;
        C8 RootPath[SCENES_PATH_CHARS];
        C8 MainFile[SCENES_INFO_CHARS]; // the main scene file relative to the root
        C8 MainPath[SCENES_PATH_CHARS]; // the resolved main scene path
        Bool Mipmaps;
        GltfSceneHandle Active;
        C8 ActivePath[SCENES_PATH_CHARS]; // relative to the root ("" when none)
        Bool SwitchPending;
        C8 PendingPath[SCENES_PATH_CHARS]; // relative to the root
        Bool MainFailed; // the main scene load completed without a scene
        Bool QuitRequested;
        ContainerArray* Logic; // ScenesLogicRecord elements
} ScenesState;

static ScenesState GlobalScenes;

// Forward declarations of the completion handlers (the glTF loads call back)

static void ScenesMainComplete(GltfSceneHandle Scene, void* UserData);
static void ScenesSwitchComplete(GltfSceneHandle Scene, void* UserData);

// Lifetime

Bool Scenes_Initialize(const ScenesParams* Params)
{
        MemoryGpParams GpParams;
        C8 Root[SCENES_PATH_CHARS];
        STR MainFile;

        if (GlobalScenes.Initialized)
        {
                return true;
        }
        if (!Memory_IsInitialized() || !Gltf_IsInitialized() || !FileSystem_IsInitialized())
        {
                return false;
        }
        memset(&GlobalScenes, 0, sizeof(GlobalScenes));
        Root[0] = '\0';
        if (Params != NULL && Params->RootPath != NULL && Params->RootPath[0] != '\0')
        {
                Utils_CopyString(Root, Params->RootPath, (ISize)sizeof(Root));
        }
        else
        {
                C8 Exe[SCENES_PATH_CHARS];

                if (FileSystem_ExeDirectory(Exe, (ISize)sizeof(Exe)))
                {
                        Utils_CopyString(Root, Exe, (ISize)sizeof(Root)); // the executable's directory is the default root
                }
        }
        MainFile = Params != NULL && Params->MainScenePath != NULL && Params->MainScenePath[0] != '\0' ? Params->MainScenePath : SCENES_MAIN_FILE;
        if (FileSystem_PathJoin(GlobalScenes.MainPath, (ISize)sizeof(GlobalScenes.MainPath), Root, MainFile) == (ISize)-1)
        {
                return false;
        }
        Utils_CopyString(GlobalScenes.RootPath, Root, (ISize)sizeof(GlobalScenes.RootPath));
        Utils_CopyString(GlobalScenes.MainFile, MainFile, (ISize)sizeof(GlobalScenes.MainFile));
        GlobalScenes.Mipmaps = Params != NULL && Params->Mipmaps;
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = Params != NULL && Params->Name != NULL ? Params->Name : "scenes";
        GlobalScenes.Gp = MemoryGp_Create(&GpParams);
        GlobalScenes.Logic = ContainerArray_Create(GlobalScenes.Gp, (ISize)sizeof(ScenesLogicRecord), MemoryTagAssets);
        if (GlobalScenes.Gp == NULL || GlobalScenes.Logic == NULL)
        {
                Scenes_Shutdown();
                return false;
        }
        GlobalScenes.Initialized = true;

        // the engine always loads the main scene: the load never blocks, the
        // completion (a Jobs_RunCompletions pass of the game loop) activates it
        {
                GltfLoadParams Load;

                memset(&Load, 0, sizeof(Load));
                Load.Path = GlobalScenes.MainPath;
                Load.Mipmaps = GlobalScenes.Mipmaps;
                Load.Complete = ScenesMainComplete;
                if (!Gltf_LoadAsync(&Load))
                {
                        Scenes_Shutdown(); // the jobs module is gone: the engine is broken
                        return false;
                }
        }
        return true;
}

void Scenes_Shutdown()
{
        if (GlobalScenes.Active != GLTF_SCENE_INVALID)
        {
                GltfScene_Destroy(GlobalScenes.Active);
        }
        ContainerArray_Destroy(GlobalScenes.Logic);
        if (GlobalScenes.Gp != NULL)
        {
                MemoryGp_Destroy(GlobalScenes.Gp);
        }
        memset(&GlobalScenes, 0, sizeof(GlobalScenes));
}

Bool Scenes_IsInitialized()
{
        return GlobalScenes.Initialized;
}

// The load completions (main thread, through Jobs_RunCompletions)

static void ScenesMainComplete(GltfSceneHandle Scene, void* UserData)
{
        UTILS_UNUSED(UserData);
        if (Scene == GLTF_SCENE_INVALID)
        {
                GlobalScenes.MainFailed = true; // a missing or broken main scene: the engine runs without one
                return;
        }
        if (GlobalScenes.Active != GLTF_SCENE_INVALID)
        {
                GltfScene_Destroy(GlobalScenes.Active); // a racing switch activated first: the main scene replaces it
        }
        GlobalScenes.Active = Scene;
        Utils_CopyString(GlobalScenes.ActivePath, GlobalScenes.MainFile, (ISize)sizeof(GlobalScenes.ActivePath));
}

static void ScenesSwitchComplete(GltfSceneHandle Scene, void* UserData)
{
        UTILS_UNUSED(UserData);
        GlobalScenes.SwitchPending = false;
        if (Scene == GLTF_SCENE_INVALID)
        {
                return; // the failed switch keeps the current scene
        }
        if (GlobalScenes.Active != GLTF_SCENE_INVALID)
        {
                GltfScene_Destroy(GlobalScenes.Active);
        }
        GlobalScenes.Active = Scene;
        Utils_CopyString(GlobalScenes.ActivePath, GlobalScenes.PendingPath, (ISize)sizeof(GlobalScenes.ActivePath));
}

// Switching

Bool Scenes_Switch(STR ScenePath)
{
        GltfLoadParams Load;
        C8 Path[SCENES_PATH_CHARS];

        if (!GlobalScenes.Initialized || ScenePath == NULL || ScenePath[0] == '\0' || GlobalScenes.SwitchPending)
        {
                return false;
        }
        if (FileSystem_PathJoin(Path, (ISize)sizeof(Path), GlobalScenes.RootPath, ScenePath) == (ISize)-1)
        {
                return false;
        }
        memset(&Load, 0, sizeof(Load));
        Load.Path = Path;
        Load.Mipmaps = GlobalScenes.Mipmaps;
        Load.Complete = ScenesSwitchComplete;
        if (!Gltf_LoadAsync(&Load))
        {
                return false;
        }
        Utils_CopyString(GlobalScenes.PendingPath, ScenePath, (ISize)sizeof(GlobalScenes.PendingPath));
        GlobalScenes.SwitchPending = true;
        return true;
}

Bool Scenes_SwitchToMain()
{
        return Scenes_Switch(GlobalScenes.MainFile);
}

Bool Scenes_ShouldQuit()
{
        return GlobalScenes.QuitRequested;
}

// Logic

Bool Scenes_RegisterLogic(STR Name, ScenesLogicFn Callback, void* UserData)
{
        ScenesLogicRecord* Records;
        ScenesLogicRecord Record;
        U64 NameHash;
        U32 Count;
        U32 I;

        if (!GlobalScenes.Initialized || Name == NULL || Name[0] == '\0' || Callback == NULL)
        {
                return false;
        }
        if (strlen(Name) >= (USize)SCENES_LOGIC_CHARS)
        {
                return false;
        }
        NameHash = Hash_String64(Name);
        Records = (ScenesLogicRecord*)ContainerArray_GetBuffer(GlobalScenes.Logic);
        Count = ContainerArray_GetCount(GlobalScenes.Logic);
        for (I = 0; I < Count; ++I)
        {
                if (Records[I].NameHash == NameHash && strcmp(Records[I].Name, Name) == 0)
                {
                        Records[I].Callback = Callback; // the same name replaces its binding
                        Records[I].UserData = UserData;
                        return true;
                }
        }
        memset(&Record, 0, sizeof(Record));
        Utils_CopyString(Record.Name, Name, (ISize)sizeof(Record.Name));
        Record.NameHash = NameHash;
        Record.Callback = Callback;
        Record.UserData = UserData;
        return ContainerArray_Push(GlobalScenes.Logic, &Record) != NULL;
}

/* Fire one logic name: the built-ins first, the registered callbacks after
 * (an unknown name fires nothing). */
static void ScenesFireLogic(STR Name, STR Scene)
{
        ScenesLogicEvent Event;
        ScenesLogicRecord* Records;
        U64 NameHash;
        U32 Count;
        U32 I;

        if (Name == NULL || Name[0] == '\0')
        {
                return;
        }
        if (strcmp(Name, "Quit") == 0)
        {
                GlobalScenes.QuitRequested = true;
                return;
        }
        if (strcmp(Name, "LoadScene") == 0)
        {
                if (Scene != NULL && Scene[0] != '\0')
                {
                        Scenes_Switch(Scene);
                }
                return;
        }
        NameHash = Hash_String64(Name);
        Records = (ScenesLogicRecord*)ContainerArray_GetBuffer(GlobalScenes.Logic);
        Count = ContainerArray_GetCount(GlobalScenes.Logic);
        for (I = 0; I < Count; ++I)
        {
                if (Records[I].NameHash == NameHash && strcmp(Records[I].Name, Name) == 0)
                {
                        memset(&Event, 0, sizeof(Event));
                        Event.Name = Records[I].Name;
                        Event.Scene = Scene != NULL ? Scene : "";
                        Records[I].Callback(&Event, Records[I].UserData);
                        return;
                }
        }
}

// The click picking

/* The entry distance of the ray into the axis aligned box, or false when it
 * misses (the standard slab test). */
static Bool ScenesRayHitsBounds(const F32 Origin[3], const F32 Direction[3], const F32 Min[3], const F32 Max[3], F32* OutDistance)
{
        F32 TMin = 0.0f;
        F32 TMax = 3.0e38f; // FLT_MAX, without the float.h include
        U32 K;

        for (K = 0; K < 3; ++K)
        {
                if (fabsf(Direction[K]) < 1e-8f)
                {
                        if (Origin[K] < Min[K] || Origin[K] > Max[K])
                        {
                                return false; // parallel and outside the slabs
                        }
                }
                else
                {
                        F32 Inv = 1.0f / Direction[K];
                        F32 T0 = (Min[K] - Origin[K]) * Inv;
                        F32 T1 = (Max[K] - Origin[K]) * Inv;

                        if (T0 > T1)
                        {
                                F32 Swap = T0;

                                T0 = T1;
                                T1 = Swap;
                        }
                        if (T0 > TMin)
                        {
                                TMin = T0;
                        }
                        if (T1 < TMax)
                        {
                                TMax = T1;
                        }
                        if (TMin > TMax)
                        {
                                return false;
                        }
                }
        }
        *OutDistance = TMin;
        return true;
}

/* The cursor ray of the frame: unproject the mouse position at the near and
 * the far plane through the inverse view projection (the same matrices the
 * renderer builds). Returns false when the ray cannot be built. */
static Bool ScenesCursorRay(const ScenesFrame* Frame, F32 Origin[3], F32 Direction[3])
{
        F32 View[16];
        F32 Proj[16];
        F32 ViewProj[16];
        F32 Inverse[16];
        F32 Up[3] = { 0.0f, 1.0f, 0.0f };
        F32 Near[3];
        F32 Far[3];
        F32 Ndc[2];
        F32 Length;
        I32 MouseX;
        I32 MouseY;
        I32 Width = 0;
        I32 Height = 0;

        UiWindow_GetFramebufferSize(Frame->Window, &Width, &Height);
        if (Width <= 0 || Height <= 0)
        {
                return false;
        }
        Io_GetMousePosition(&MouseX, &MouseY);
        Ndc[0] = 2.0f * (F32)MouseX / (F32)Width - 1.0f;
        Ndc[1] = 2.0f * (F32)MouseY / (F32)Height - 1.0f; // the Vulkan NDC y axis points down, like the screen
        MathLookAt(View, Frame->Camera.Position, Frame->Camera.Target, Up);
        MathPerspective(Proj, Frame->Camera.FovYRadians, (F32)Width / (F32)Height, Frame->Camera.NearZ, Frame->Camera.FarZ);
        MathMultiply(ViewProj, Proj, View);
        if (!MathInverse(Inverse, ViewProj))
        {
                return false;
        }
        {
                F32 Corners[2][4]; // x, y, z of the NDC point, w = 1
                U32 P;

                Corners[0][0] = Ndc[0];
                Corners[0][1] = Ndc[1];
                Corners[0][2] = 0.0f; // the near plane
                Corners[0][3] = 1.0f;
                Corners[1][0] = Ndc[0];
                Corners[1][1] = Ndc[1];
                Corners[1][2] = 1.0f; // the far plane
                Corners[1][3] = 1.0f;
                for (P = 0; P < 2; ++P)
                {
                        F32 Point[4];
                        U32 Row;

                        for (Row = 0; Row < 4; ++Row)
                        {
                                Point[Row] = Inverse[Row] * Corners[P][0] + Inverse[4 + Row] * Corners[P][1]
                                        + Inverse[8 + Row] * Corners[P][2] + Inverse[12 + Row] * Corners[P][3];
                        }
                        if (fabsf(Point[3]) < 1e-8f)
                        {
                                return false;
                        }
                        if (P == 0)
                        {
                                Near[0] = Point[0] / Point[3];
                                Near[1] = Point[1] / Point[3];
                                Near[2] = Point[2] / Point[3];
                        }
                        else
                        {
                                Far[0] = Point[0] / Point[3];
                                Far[1] = Point[1] / Point[3];
                                Far[2] = Point[2] / Point[3];
                        }
                }
        }
        Direction[0] = Far[0] - Near[0];
        Direction[1] = Far[1] - Near[1];
        Direction[2] = Far[2] - Near[2];
        Length = sqrtf(Direction[0] * Direction[0] + Direction[1] * Direction[1] + Direction[2] * Direction[2]);
        if (Length < 1e-8f)
        {
                return false;
        }
        Direction[0] /= Length;
        Direction[1] /= Length;
        Direction[2] /= Length;
        Origin[0] = Frame->Camera.Position[0];
        Origin[1] = Frame->Camera.Position[1];
        Origin[2] = Frame->Camera.Position[2];
        return true;
}

/* The click picking of the frame: the left button pressed over a logic
 * hotspot of the active scene fires exactly one action (the nearest hit). */
static void ScenesUpdatePicking(const ScenesFrame* Frame)
{
        const GltfMeshInstance* Instances;
        const GltfMeshInstance* Best;
        F32 Origin[3];
        F32 Direction[3];
        F32 BestDistance;
        U32 Count;
        U32 I;

        if (GlobalScenes.Active == GLTF_SCENE_INVALID || GlobalScenes.SwitchPending)
        {
                return;
        }
        if (!Io_IsInitialized() || Io_GetWindow() != Frame->Window || Io_IsMouseGrabbed() || !Io_IsKeyPressed(ScenesMouseLeft))
        {
                return;
        }
        Instances = GltfScene_GetInstances(GlobalScenes.Active);
        Count = GltfScene_GetInstanceCount(GlobalScenes.Active);
        if (Instances == NULL || Count == 0)
        {
                return;
        }
        if (!ScenesCursorRay(Frame, Origin, Direction))
        {
                return;
        }
        Best = NULL;
        BestDistance = 3.0e38f;
        for (I = 0; I < Count; ++I)
        {
                F32 Distance = 0.0f; // written by the hit test before the short-circuit reads it

                if (Instances[I].LogicHash == 0)
                {
                        continue;
                }
                if (ScenesRayHitsBounds(Origin, Direction, Instances[I].BoundsMin, Instances[I].BoundsMax, &Distance) && Distance < BestDistance)
                {
                        BestDistance = Distance;
                        Best = &Instances[I];
                }
        }
        if (Best != NULL)
        {
                ScenesFireLogic(Best->Logic, Best->Scene);
        }
}

void Scenes_Update(const ScenesFrame* Frame)
{
        if (!GlobalScenes.Initialized || Frame == NULL || Frame->Window == NULL || Frame->Output == NULL)
        {
                return;
        }
        ScenesUpdatePicking(Frame);
}

Bool Scenes_Draw(RendererOutput* Output)
{
        const GltfMeshInstance* Instances;
        U32 Count;
        U32 I;
        Bool Drew = false;

        if (!GlobalScenes.Initialized || Output == NULL || GlobalScenes.Active == GLTF_SCENE_INVALID)
        {
                return false;
        }
        Instances = GltfScene_GetInstances(GlobalScenes.Active);
        Count = GltfScene_GetInstanceCount(GlobalScenes.Active);
        if (Instances == NULL || Count == 0)
        {
                return false;
        }
        for (I = 0; I < Count; ++I)
        {
                if (RendererOutput_DrawMesh(Output, Instances[I].Mesh, Instances[I].Transform))
                {
                        Drew = true;
                }
        }
        return Drew;
}

// The active scene

Bool Scenes_GetCamera(RendererCamera* Out)
{
        if (!GlobalScenes.Initialized || GlobalScenes.Active == GLTF_SCENE_INVALID)
        {
                return false;
        }
        return GltfScene_GetCamera(GlobalScenes.Active, Out);
}

Bool Scenes_GetSun(F32 Direction[3], F32 Color[3])
{
        if (!GlobalScenes.Initialized || GlobalScenes.Active == GLTF_SCENE_INVALID)
        {
                return false;
        }
        return GltfScene_GetSun(GlobalScenes.Active, Direction, Color);
}

const RendererLight* Scenes_GetLights(U32* OutCount)
{
        if (OutCount != NULL)
        {
                *OutCount = 0;
        }
        if (!GlobalScenes.Initialized || GlobalScenes.Active == GLTF_SCENE_INVALID)
        {
                return NULL;
        }
        return GltfScene_GetLights(GlobalScenes.Active, OutCount);
}

void Scenes_GetInfo(ScenesInfo* Out)
{
        if (Out == NULL)
        {
                return;
        }
        memset(Out, 0, sizeof(*Out));
        if (!GlobalScenes.Initialized)
        {
                return;
        }
        Utils_CopyString(Out->ActivePath, GlobalScenes.ActivePath, (ISize)sizeof(Out->ActivePath));
        Utils_CopyString(Out->PendingPath, GlobalScenes.PendingPath, (ISize)sizeof(Out->PendingPath));
        Out->SwitchPending = GlobalScenes.SwitchPending;
        Out->MainFailed = GlobalScenes.MainFailed;
        if (GlobalScenes.Active != GLTF_SCENE_INVALID)
        {
                GltfSceneStats Stats;

                GltfScene_GetStats(GlobalScenes.Active, &Stats);
                Out->InstanceCount = Stats.MeshInstanceCount;
                Out->TextureCount = Stats.TextureCount;
                Out->FailedTextureCount = Stats.FailedTextureCount;
                Out->StreamedTextureBytes = Stats.StreamedTextureBytes;
        }
}
