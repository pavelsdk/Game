/*
        Editor.c - the Phosphor editor application: the kernel module ladder
        (the same one the client runs), the main window and the frame that
        renders the open world through the clustered deferred renderer and
        draws the editor UI over it through the renderer overlay.
*/

#include "Editor.h"
#include "EditorIcons.h"

#include <stdio.h>
#include <string.h>
#include <math.h>

// The right panel tabs.
enum
{
        EditorTabWorld = 0,
        EditorTabMaterials = 1,
        EditorTabMap = 2,
        EditorTabCount = 3
};

static U32 GlobalRightTab = EditorTabWorld;

/* The window events feed the UI input; a close request stops the loop. */

static void EditorEvent(const UiEvent* Event)
{
        EditorState* State = (EditorState*)UiWindow_GetUserData(Event->Window);

        if (State == NULL)
        {
                return;
        }
        if (Event->Type == UiEventWindowClose)
        {
                State->Running = false;
                return;
        }
        if (Event->Type == UiEventFilesDrop && Event->Files != NULL && Event->FileCount > 0)
        {
                // open the first supported dropped file (maps and gltf scenes)
                U32 I;

                for (I = 0; I < Event->FileCount; ++I)
                {
                        if (Asset_GetFormat(Event->Files[I]) != AssetFormatUnknown)
                        {
                                EditorWorld_Open(State, Event->Files[I]);
                                break;
                        }
                }
                return;
        }
        EditorUi_Event(&State->Ui, Event);
}

// The chrome: menu bar, toolbar, status bar

/* One menu of the menu bar: opens on click, switches on hover while open,
 * returns the picked item index or EDITOR_NO_SELECTION. */

static U32 EditorMenuBarMenu(EditorState* State, EditorRect Rect, STR Label, const STR* Items, U32 Count)
{
        EditorUi* Ui = &State->Ui;
        static U32 Open = EDITOR_NO_SELECTION; // the open menu of this bar
        U32 Id = EditorUiId(Ui, Label, 0x4E8);
        Bool Hover = EditorRectContains(Rect, Ui->Input.MouseX, Ui->Input.MouseY);
        if (Ui->Input.MousePressed[0])
        {
                if (Hover)
                {
                        Open = Open == Id ? EDITOR_NO_SELECTION : Id;
                        Ui->Input.MousePressed[0] = false;
                }
                else if (Open == Id && Ui->DropdownOpen && !EditorRectContains(Ui->DropdownBounds, Ui->Input.MouseX, Ui->Input.MouseY))
                {
                        Open = EDITOR_NO_SELECTION; // a click outside the open list closes it
                        Ui->DropdownOpen = false;
                        Ui->Input.MousePressed[0] = false;
                }
                else if (Open != EDITOR_NO_SELECTION && !Ui->DropdownOpen)
                {
                        // a click elsewhere closes the open menu
                        Open = EDITOR_NO_SELECTION;
                }
        }
        if (Open != EDITOR_NO_SELECTION && Hover && Open != Id)
        {
                Open = Id; // hover switches between the open menus
        }
        if (Open == Id && !Ui->DropdownOpen)
        {
                Open = EDITOR_NO_SELECTION; // Esc (or anything else) closed the popup: stay closed, do not republish it next frame
        }
        if (Open != Id && Ui->DropdownActive == Id)
        {
                Ui->DropdownOpen = false; // the menu just closed, drop its popup
        }
        if (Open == Id)
        {
                EditorRect List = Rect;
                U32 I;

                List.Y += Rect.Height;
                List.Width = 190.0f;
                List.Height = EDITOR_UI_ROW_HEIGHT * (F32)Count + 4.0f;
                if (List.Y + List.Height > Ui->Height)
                {
                        List.Y = Rect.Y - List.Height; // flip above the menu header
                        if (List.Y < 0.0f)
                        {
                                List.Y = 0.0f;
                        }
                }
                Ui->DropdownBounds = List;
                Ui->DropdownItems = Items;
                Ui->DropdownCount = Count;
                Ui->DropdownSelected = EDITOR_NO_SELECTION;
                Ui->DropdownOpen = true;
                Ui->DropdownActive = Id;
                for (I = 0; I < Count; ++I)
                {
                        EditorRect Row;

                        Row.X = List.X;
                        Row.Y = List.Y + 2.0f + EDITOR_UI_ROW_HEIGHT * (F32)I;
                        Row.Width = List.Width;
                        Row.Height = EDITOR_UI_ROW_HEIGHT;
                        if (Ui->Input.MousePressed[0] && EditorRectContains(Row, Ui->Input.MouseX, Ui->Input.MouseY))
                        {
                                Ui->Input.MousePressed[0] = false;
                                Open = EDITOR_NO_SELECTION;
                                Ui->DropdownOpen = false;
                                return I;
                        }
                }
        }
        EditorUi_Rect(Ui, Rect, Open == Id ? Ui->Theme.PanelOverlay : (Hover ? Ui->Theme.RowHover : Ui->Theme.Window));
        EditorUi_Text(Ui, Rect.X + 12.0f, EditorUi_TextY(Rect, Ui->Fonts.Heading), Label, Ui->Fonts.Heading, Ui->Theme.Text);
        return EDITOR_NO_SELECTION;
}

/* The header of one menu item: the width follows the label so nothing clips. */
static F32 EditorMenuHeaderWidth(EditorUi* Ui, STR Label)
{
        return EditorUi_TextWidth(Ui, Label, Ui->Fonts.Heading) + 24.0f;
}

static void EditorMenuBar(EditorState* State, EditorRect Rect)
{
        EditorUi* Ui = &State->Ui;

        EditorUi_Rect(Ui, Rect, Ui->Theme.Window);
        EditorUi_HLine(Ui, Rect.X, Rect.Y + Rect.Height - 1.0f, Rect.Width, Ui->Theme.Border);
        {
                static const STR FileItems[] = { "Open map...", "Reload world", "Close world" };
                static const STR ViewItems[] = { "Asset browser", "Inspector" };
                static const STR HelpItems[] = { "About Phosphor Editor" };
                EditorRect Menu;

                Menu.X = Rect.X + 4.0f;
                Menu.Y = Rect.Y + 2.0f;
                Menu.Width = EditorMenuHeaderWidth(Ui, "File");
                Menu.Height = Rect.Height - 4.0f;
                switch (EditorMenuBarMenu(State, Menu, "File", FileItems, 3))
                {
                        case 0:
                                State->ShowAssets = true; // the browser is the open dialog
                                snprintf(State->Status, sizeof(State->Status), "pick a .pmap or .gltf in the asset browser");
                                break;
                        case 1:
                                EditorWorld_Reload(State);
                                break;
                        case 2:
                                EditorWorld_Close(State);
                                break;
                        default:
                                break;
                }
                Menu.X += Menu.Width + 2.0f;
                Menu.Width = EditorMenuHeaderWidth(Ui, "View");
                switch (EditorMenuBarMenu(State, Menu, "View", ViewItems, 2))
                {
                        case 0:
                                State->ShowAssets = !State->ShowAssets;
                                break;
                        case 1:
                                State->ShowInspector = !State->ShowInspector;
                                break;
                        default:
                                break;
                }
                Menu.X += Menu.Width + 2.0f;
                Menu.Width = EditorMenuHeaderWidth(Ui, "Help");
                switch (EditorMenuBarMenu(State, Menu, "Help", HelpItems, 1))
                {
                        case 0:
                                snprintf(State->Status, sizeof(State->Status), "Phosphor Editor - kernel %s - clustered deferred renderer with PhosphorGI", Kernel_GetVersion());
                                break;
                        default:
                                break;
                }
        }
        // the window title lives on the right of the bar
        EditorUi_TextRight(Ui, Rect, "Phosphor Editor", Ui->Fonts.Heading, Ui->Theme.TextFaint);
}

static void EditorToolbar(EditorState* State, EditorRect Rect)
{
        EditorUi* Ui = &State->Ui;

        EditorUi_Rect(Ui, Rect, Ui->Theme.Panel);
        EditorUi_HLine(Ui, Rect.X, Rect.Y + Rect.Height - 1.0f, Rect.Width, Ui->Theme.Border);
        {
                EditorRect Row = EditorRectShrink(Rect, 6.0f);
                EditorRect Button;

                Button = EditorRectCutLeft(&Row, 32.0f);
                if (EditorUi_ToggleButton(Ui, Button, EDITOR_ICON_FOLDER, "Asset browser", &State->ShowAssets))
                {
                }
                Button = EditorRectCutLeft(&Row, 32.0f);
                if (EditorUi_ToggleButton(Ui, Button, EDITOR_ICON_PANEL, "Inspector", &State->ShowInspector))
                {
                }
                Button = EditorRectCutLeft(&Row, 8.0f); // a spacer
                EditorUi_VLine(Ui, Button.X, Button.Y + 4.0f, Button.Height - 8.0f, Ui->Theme.Border);
                Button = EditorRectCutLeft(&Row, 32.0f);
                {
                        Bool Tab = GlobalRightTab == EditorTabWorld;

                        if (EditorUi_ToggleButton(Ui, Button, EDITOR_ICON_LAYERS, "World outliner", &Tab))
                        {
                                GlobalRightTab = EditorTabWorld;
                        }
                }
                Button = EditorRectCutLeft(&Row, 32.0f);
                {
                        Bool Tab = GlobalRightTab == EditorTabMaterials;
                        if (EditorUi_ToggleButton(Ui, Button, EDITOR_ICON_PALETTE, "Material editor", &Tab))
                        {
                                GlobalRightTab = EditorTabMaterials;
                        }
                }
                Button = EditorRectCutLeft(&Row, 32.0f);
                {
                        Bool Tab = GlobalRightTab == EditorTabMap;
                        if (EditorUi_ToggleButton(Ui, Button, EDITOR_ICON_MAP, "Map document", &Tab))
                        {
                                GlobalRightTab = EditorTabMap;
                        }
                }
        }
}

static void EditorStatusBar(EditorState* State, EditorRect Rect)
{
        EditorUi* Ui = &State->Ui;
        RendererStats Stats;
        RendererStreamingStats Streaming;
        C8 Text[96];
        Bool HaveStats;

        EditorUi_Rect(Ui, Rect, Ui->Theme.Panel);
        EditorUi_HLine(Ui, Rect.X, Rect.Y, Rect.Width, Ui->Theme.Border);
        EditorUi_Icon(Ui, Rect.X + 8.0f, Rect.Y + (Rect.Height - 15.0f) * 0.5f, 15.0f, EDITOR_ICON_INFO, Ui->Theme.Accent);
        HaveStats = RendererOutput_GetStats(State->Output, &Stats);
        memset(&Streaming, 0, sizeof(Streaming));
        if (HaveStats)
        {
                Renderer_GetStreamingStats(&Streaming);
        }
        snprintf(Text, sizeof(Text), "%u fps   %u draws   %u lights   %.0f MiB textures",
                (U32)(HaveStats && Stats.SmoothedCpuFrameMs > 0.01f ? 1000.0f / Stats.SmoothedCpuFrameMs : 0.0f),
                HaveStats ? Stats.DrawCalls : 0, HaveStats ? Stats.LightCount : 0,
                HaveStats ? (F64)Streaming.DeviceBytes / 1048576.0 : 0.0);
        if (HaveStats)
        {
                EditorUi_TextRight(Ui, Rect, Text, Ui->Fonts.BodySmall, Ui->Theme.TextFaint);
        }
        {
                // clip the status message against the right block so they never overlap
                EditorRect Left = EditorRectShrink(Rect, 6.0f);
                F32 RightEdge = HaveStats ? Rect.X + Rect.Width - 6.0f - EditorUi_TextWidth(Ui, Text, Ui->Fonts.BodySmall) - 12.0f
                        : Rect.X + Rect.Width - 6.0f;

                if (Left.X + Left.Width > RightEdge)
                {
                        Left.Width = RightEdge - Left.X;
                }
                if (Left.Width > 24.0f)
                {
                        EditorUi_TextClipped(Ui, Left, State->Status, Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                }
        }
}

// The layout splitters

/* Draggable vertical splitter at X: returns the new position. Id keys the
 * drag to this splitter (the address of the caller's stored width, stable). */

static F32 EditorSplitter(EditorState* State, F32 X, F32 Y, F32 Height, F32 Min, F32 Max, U32 Id)
{
        EditorUi* Ui = &State->Ui;
        EditorRect Rect;

        Rect.X = X - EDITOR_UI_SPLITTER_WIDTH * 0.5f;
        Rect.Y = Y;
        Rect.Width = EDITOR_UI_SPLITTER_WIDTH;
        Rect.Height = Height;
        if (Ui->Input.MousePressed[0] && EditorRectContains(Rect, Ui->Input.MouseX, Ui->Input.MouseY) && Ui->Active == 0)
        {
                Ui->Active = Id;
                Ui->Input.MousePressed[0] = false;
        }
        if (Ui->Active == Id && Ui->Input.MouseDown[0])
        {
                X = Ui->Input.MouseX;
                if (X < Min)
                {
                        X = Min;
                }
                if (X > Max)
                {
                        X = Max;
                }
        }
        else if (Ui->Active == Id)
        {
                Ui->Active = 0;
        }
        EditorUi_Rect(Ui, Rect, EditorRectContains(Rect, Ui->Input.MouseX, Ui->Input.MouseY)
                || Ui->Active == Id ? Ui->Theme.AccentDim : Ui->Theme.Panel);
        return X;
}

// The frame

void EditorFrame(EditorState* State, Bool PollEvents)
{
        EditorUi* Ui = &State->Ui;
        RendererCamera Camera;
        RendererEnvironment Environment;
        EditorRect Viewport;
        I32 WindowWidth = 0;
        I32 WindowHeight = 0;
        Bool Valid;

        if (PollEvents)
        {
                Ui_PollEvents();
        }
        if (UiWindow_ShouldClose(State->Window) || Ui_ShouldQuit())
        {
                State->Running = false;
        }
        UiWindow_GetFramebufferSize(State->Window, &WindowWidth, &WindowHeight);
        if (WindowWidth <= 0 || WindowHeight <= 0)
        {
                // minimized: nothing renders, sleep until the next message
                // instead of busy-spinning through empty frames
                Ui_WaitEvents(UI_WAIT_INFINITE);
                return;
        }
        EditorViewport_PollOpen(State); // the pending world load, when it finished
        EditorUi_BeginFrame(Ui, (F32)WindowWidth, (F32)WindowHeight);

        // the layout: menu, toolbar, panels around the viewport, status bar
        Viewport.X = 0.0f;
        Viewport.Y = 0.0f;
        Viewport.Width = (F32)WindowWidth;
        Viewport.Height = (F32)WindowHeight;
        if (WindowWidth > 0 && WindowHeight > 0)
        {
                EditorRect Bounds = Viewport;

                EditorUi_Rect(Ui, Bounds, Ui->Theme.Window);
                EditorMenuBar(State, EditorRectCutTop(&Bounds, EDITOR_UI_MENU_HEIGHT));
                EditorToolbar(State, EditorRectCutTop(&Bounds, EDITOR_UI_TOOLBAR_HEIGHT));
                // the status bar is claimed before the panels so they never
                // reach under it
                EditorStatusBar(State, EditorRectCutBottom(&Bounds, EDITOR_UI_STATUS_HEIGHT));

                // left panel and its splitter
                if (State->ShowAssets)
                {
                        EditorRect Panel = Bounds;
                        F32 X;

                        Panel.Width = State->LeftPanelWidth;
                        X = EditorSplitter(State, Panel.X + Panel.Width, Bounds.Y, Bounds.Height, EDITOR_UI_PANEL_MIN_WIDTH, Bounds.Width * 0.5f, 0x5F1A01);
                        State->LeftPanelWidth = X - Panel.X;
                        Panel.Width = State->LeftPanelWidth;
                        EditorAssets_Panel(State, Panel);
                        Bounds.X += State->LeftPanelWidth + EDITOR_UI_SPLITTER_WIDTH;
                        Bounds.Width -= State->LeftPanelWidth + EDITOR_UI_SPLITTER_WIDTH;
                }

                // right panel and its splitter
                if (State->ShowInspector)
                {
                        EditorRect Panel = Bounds;
                        F32 X;

                        Panel.X = Bounds.X + Bounds.Width - State->RightPanelWidth;
                        Panel.Width = State->RightPanelWidth;
                        X = EditorSplitter(State, Panel.X, Bounds.Y, Bounds.Height, Bounds.X + EDITOR_UI_PANEL_MIN_WIDTH, Bounds.X + Bounds.Width - EDITOR_UI_PANEL_MIN_WIDTH, 0x5F1A02);
                        State->RightPanelWidth = Bounds.X + Bounds.Width - X;
                        Panel.X = Bounds.X + Bounds.Width - State->RightPanelWidth;
                        Panel.Width = State->RightPanelWidth;
                        {
                                EditorRect Tabs = EditorRectCutTop(&Panel, EDITOR_UI_TAB_HEIGHT);
                                EditorRect Tab = Tabs;
                                F32 TabWidth = Tabs.Width / (F32)EditorTabCount;

                                EditorUi_Rect(Ui, Tabs, Ui->Theme.PanelRaised);
                                Tab.Width = TabWidth;
                                if (EditorUi_Tab(Ui, Tab, "World", GlobalRightTab == EditorTabWorld))
                                {
                                        GlobalRightTab = EditorTabWorld;
                                }
                                Tab.X += TabWidth;
                                if (EditorUi_Tab(Ui, Tab, "Materials", GlobalRightTab == EditorTabMaterials))
                                {
                                        GlobalRightTab = EditorTabMaterials;
                                }
                                Tab.X += TabWidth;
                                if (EditorUi_Tab(Ui, Tab, "Map", GlobalRightTab == EditorTabMap))
                                {
                                        GlobalRightTab = EditorTabMap;
                                }
                        }
                        if (GlobalRightTab == EditorTabWorld)
                        {
                                EditorMap_OutlinerPanel(State, Panel);
                        }
                        else if (GlobalRightTab == EditorTabMaterials)
                        {
                                EditorMaterial_Panel(State, Panel);
                        }
                        else
                        {
                                EditorMap_DocumentPanel(State, Panel);
                        }
                        Bounds.Width -= State->RightPanelWidth + EDITOR_UI_SPLITTER_WIDTH;
                }

                EditorViewport_Panel(State, Bounds);
                Viewport = Bounds; // the visible world area: the camera centers the orbit target on it
        }

        // the render side: camera from the orbit state (the projection center
        // shifted so the orbit target sits in the middle of the visible
        // viewport), the world draw, then the UI overlay on top of the
        // composed frame
        EditorViewport_Camera(&Camera, Viewport, (F32)WindowWidth, (F32)WindowHeight);
        EditorViewport_Environment(&Environment);
        Valid = RendererOutput_BeginFrame(State->Output, &Camera, &Environment, State->World.Lights, State->World.LightCount);
        if (Valid)
        {
                EditorViewport_DrawWorld(State, &Camera);
        }
        EditorUi_Flush(Ui, State->Output);
        if (!RendererOutput_EndFrame(State->Output))
        {
                State->Running = false;
        }
        ++State->Frame;
}

/* Frame callback of the modal move / size loop (the main loop is blocked
 * inside Ui_PollEvents for the whole drag). */

static void EditorModalFrame(void* UserData)
{
        EditorFrame((EditorState*)UserData, false);
}

// Entry point

int main(int ArgCount, C8** Arguments)
{
        MemoryInitParams MemoryParams;
        FileSystemParams FileSystemArguments;
        ThreadingParams ThreadingArguments;
        MapParams MapArguments;
        AssetParams AssetArguments;
        UiParams UiArguments;
        RendererParams RendererArguments;
        RendererStreamingParams StreamingArguments;
        FontParams FontArguments;
        UiWindowParams WindowParams;
        RendererOutputParams OutputParams;
        RendererAdapter Adapter;
        CrashParams CrashArguments;
        EditorState State;
        UiWindow* Window;
        RendererOutput* Output;

        (void)ArgCount;
        (void)Arguments;
        printf("kernel version is %s\n", Kernel_GetVersion());

        // the module ladder, the same order and rules as the client
        memset(&MemoryParams, 0, sizeof(MemoryParams));
        MemoryParams.ReserveBytes = (ISize)4 * 1024 * 1024 * 1024; // the map and asset gps carry 1 GiB and 512 MiB large arenas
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
        Crash_Mark("editor startup");
        if (!Shaders_Initialize())
        {
                printf("shaders module failed to initialize: %s\n", Shaders_GetLastError());
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        Crash_Mark("shaders module initialized");
        memset(&FileSystemArguments, 0, sizeof(FileSystemArguments));
        if (!FileSystem_Initialize(&FileSystemArguments))
        {
                printf("file system module failed to initialize\n");
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        memset(&ThreadingArguments, 0, sizeof(ThreadingArguments));
        if (!Threading_Initialize(&ThreadingArguments))
        {
                printf("threading module failed to initialize\n");
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        memset(&MapArguments, 0, sizeof(MapArguments));
        if (!Map_Initialize(&MapArguments))
        {
                printf("map module failed to initialize\n");
                Threading_Shutdown();
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        memset(&AssetArguments, 0, sizeof(AssetArguments));
        if (!Asset_Initialize(&AssetArguments))
        {
                printf("asset module failed to initialize\n");
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        memset(&UiArguments, 0, sizeof(UiArguments));
        if (!Ui_Initialize(&UiArguments))
        {
                printf("ui module failed to initialize\n");
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        Crash_Mark("ui module initialized");
        memset(&RendererArguments, 0, sizeof(RendererArguments));
        RendererArguments.Debug = true;
        if (!Renderer_Initialize(&RendererArguments))
        {
                printf("renderer module failed to initialize: %s\n", Renderer_GetLastError());
                Ui_Shutdown();
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        memset(&Adapter, 0, sizeof(Adapter));
        Renderer_GetAdapter(&Adapter);
        printf("renderer adapter: %s\n", Adapter.Name);
        Crash_Mark("renderer module initialized");
        memset(&FontArguments, 0, sizeof(FontArguments));
        if (!Font_Initialize(&FontArguments))
        {
                printf("font module failed to initialize\n");
                Renderer_Shutdown();
                Ui_Shutdown();
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        memset(&StreamingArguments, 0, sizeof(StreamingArguments));
        if (RendererStreaming_Start(&StreamingArguments))
        {
                RendererStreamingStats StartupStats;

                Renderer_GetStreamingStats(&StartupStats);
                printf("texture streaming: %u workers, cap %u, device budget %.0f MiB\n",
                        StartupStats.WorkerCount, StartupStats.MaxTextureSize,
                        (F64)StartupStats.DeviceBudgetBytes / 1048576.0);
        }
        else
        {
                printf("texture streaming inactive: material textures load whole (decode on load)\n");
        }

        memset(&WindowParams, 0, sizeof(WindowParams));
        WindowParams.Title = "Phosphor Editor";
        WindowParams.X = UI_WINDOW_DEFAULT; // OS placed: a hard 0,0 client origin puts the title bar off screen
        WindowParams.Y = UI_WINDOW_DEFAULT;
        WindowParams.Width = 1680;
        WindowParams.Height = 980;
        WindowParams.MinWidth = 940; // keep the three panel columns usable while sizing
        WindowParams.MinHeight = 560;
        WindowParams.Monitor = -1;
        WindowParams.Flags = UiWindowFlagResizable | UiWindowFlagMaximizeButton | UiWindowFlagMinimizeButton | UiWindowFlagAcceptFiles;
        Window = UiWindow_Create(&WindowParams);
        if (Window == NULL)
        {
                printf("window creation failed\n");
                Font_Shutdown();
                Renderer_Shutdown(); // joins the streaming workers before Threading goes away
                Ui_Shutdown();
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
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
                Font_Shutdown();
                Renderer_Shutdown();
                Ui_Shutdown();
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        Crash_Mark("renderer output created");

        memset(&State, 0, sizeof(State));
        State.Window = Window;
        State.Output = Output;
        State.Running = true;
        State.ShowAssets = true;
        State.ShowInspector = true;
        State.LeftPanelWidth = 300.0f;
        State.RightPanelWidth = 340.0f;
        State.World.SelectedEntity = EDITOR_NO_SELECTION;
        if (!EditorUi_Initialize(&State.Ui))
        {
                printf("editor ui failed to initialize: %s\n", Font_GetLastError());
                RendererOutput_Destroy(Output);
                UiWindow_Destroy(Window);
                Font_Shutdown();
                Renderer_Shutdown(); // joins the streaming workers before Threading goes away
                Ui_Shutdown();
                Asset_Shutdown();
                Map_Shutdown();
                Threading_Shutdown();
                FileSystem_Shutdown();
                Shaders_Shutdown();
                Crash_Shutdown();
                Memory_Shutdown();
                return 1;
        }
        EditorAssets_Initialize(&State);
        snprintf(State.Status, sizeof(State.Status), "welcome - pick a map in the asset browser to open it");
        Crash_Mark("editor initialized");

        UiWindow_SetEventCallback(Window, EditorEvent);
        UiWindow_SetUserData(Window, &State);

        // keep rendering while the window is dragged or resized
        Ui_SetFrameCallback(EditorModalFrame, &State);

        while (State.Running)
        {
                EditorFrame(&State, true);
        }

        Ui_SetFrameCallback(NULL, NULL);
        Crash_Mark("editor shutdown");
        if (State.WorldJob != NULL)
        {
                AssetJob_Discard(State.WorldJob); // a load still in flight must not outlive the modules
                State.WorldJob = NULL;
        }
        EditorMap_ShutdownDocument(&State);
        EditorMaterial_Shutdown();
        EditorAssets_Shutdown();
        EditorUi_Shutdown(&State.Ui);
        RendererOutput_Destroy(Output);
        UiWindow_Destroy(Window);
        Font_Shutdown();
        Renderer_Shutdown(); // stops the streaming workers first: the threading module owns their locks and join handles
        Ui_Shutdown();
        Asset_Shutdown();
        Map_Shutdown();
        Threading_Shutdown();
        FileSystem_Shutdown();
        Shaders_Shutdown();
        Crash_Shutdown();
        Memory_Shutdown();
        return 0;
}
