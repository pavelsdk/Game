/*
        Ui.c - Win32 windows, message pump, events, monitors, cursor and clipboard
        on top of the memory module. Window objects live in one internal gp.
*/

#include "UI.h"

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <string.h>

#define UI_CLASS_NAME L"PhosphorUiWindow"
#define UI_DPI_PER_MONITOR_V2 ((void*)(LONG_PTR)-4)
#define UI_DEFAULT_DPI 96
#define UI_MODAL_TIMER 1 // timer id of the move / size modal loop
#define UI_MODAL_TIMER_MS 15 // one frame callback per tick, ~66 per second

// Module state

typedef UINT(*UiGetDpiForWindowFn)(HWND Handle);
typedef HRESULT(*UiGetDpiForMonitorFn)(HMONITOR Handle, U32 Type, U32* DpiX, U32* DpiY);
typedef BOOL(*UiAdjustRectForDpiFn)(LPRECT Rect, DWORD Style, BOOL Menu, DWORD ExStyle, UINT Dpi);

typedef struct UiState
{
        volatile long Initialized;
        MemoryGp* Gp;
        volatile long ClassRegistered;
        volatile long Quit;
        UiGetDpiForWindowFn GetDpiForWindow;
        UiGetDpiForMonitorFn GetDpiForMonitor;
        UiAdjustRectForDpiFn AdjustWindowRectExForDpi;
        HMODULE Shcore;
        HCURSOR Cursors[UiCursorCount];
        HMONITOR Monitors[UI_MAX_MONITORS];
        U32 MonitorCount;
        UiFrameFn FrameCallback; // invoked on the modal loop timer
        void* FrameCallbackData;
        volatile long InFrameCallback; // reentrancy gate of the timer callback
} UiState;

static UiState GlobalUi;

/* Cursor resource ids in ANSI MAKEINTRESOURCE form: the project builds with
* the UNICODE character set, so the IDC_ macros expand to the wide variants. */
static STR UiCursorNames[UiCursorCount] =
{
        MAKEINTRESOURCEA(32512), // IDC_ARROW
        MAKEINTRESOURCEA(32513), // IDC_IBEAM
        MAKEINTRESOURCEA(32515), // IDC_CROSS
        MAKEINTRESOURCEA(32514), // IDC_WAIT
        MAKEINTRESOURCEA(32646), // IDC_SIZEALL
        MAKEINTRESOURCEA(32645), // IDC_SIZENS
        MAKEINTRESOURCEA(32644), // IDC_SIZEWE
        MAKEINTRESOURCEA(32643), // IDC_SIZENESW
        MAKEINTRESOURCEA(32642), // IDC_SIZENWSE
        MAKEINTRESOURCEA(32649), // IDC_HAND
        MAKEINTRESOURCEA(32648), // IDC_NO
        NULL // hidden
};

struct UiWindow
{
        HWND Handle;
        UiEventFn EventFn;
        void* UserData;
        DWORD Style;
        DWORD ExStyle;
        I32 MinWidth;
        I32 MinHeight;
        Bool Fullscreen;
        Bool ShouldClose;
        U32 Cursor;
        U32 PendingSurrogate;
        WINDOWPLACEMENT Restore;
};

// Event helpers

static void UiSend(UiWindow* Window, U32 Type, UiEvent* Event)
{
        if (Window == NULL || Window->EventFn == NULL)
        {
                return;
        }
        Event->Window = Window;
        Event->Type = Type;
        Event->UserData = Window->UserData;
        Window->EventFn(Event);
}

static void UiSendSimple(UiWindow* Window, U32 Type)
{
        UiEvent Event;

        if (Window == NULL || Window->EventFn == NULL)
        {
                return;
        }
        memset(&Event, 0, sizeof(Event));
        UiSend(Window, Type, &Event);
}

static void UiSendMouseButton(UiWindow* Window, U32 Type, U32 Key, LPARAM LParam)
{
        UiEvent Event;

        if (Window == NULL || Window->EventFn == NULL)
        {
                return;
        }
        memset(&Event, 0, sizeof(Event));
        Event.Key = Key;
        Event.X = GET_X_LPARAM(LParam);
        Event.Y = GET_Y_LPARAM(LParam);
        UiSend(Window, Type, &Event);
}

// Monitor helpers

static Bool UiFillMonitor(HMONITOR Handle, UiMonitor* Out)
{
        MONITORINFOEXA Info;
        DEVMODEA Mode;
        U32 DpiX = UI_DEFAULT_DPI;
        U32 DpiY = UI_DEFAULT_DPI;

        if (Handle == NULL || Out == NULL)
        {
                return false;
        }
        memset(&Info, 0, sizeof(Info));
        Info.cbSize = sizeof(Info);
        if (!GetMonitorInfoA(Handle, (MONITORINFO*)&Info))
        {
                return false;
        }
        memset(Out, 0, sizeof(UiMonitor));
        memcpy(Out->Name, Info.szDevice, sizeof(Out->Name) - 1);
        Out->Name[sizeof(Out->Name) - 1] = 0;
        Out->X = Info.rcMonitor.left;
        Out->Y = Info.rcMonitor.top;
        Out->Width = Info.rcMonitor.right - Info.rcMonitor.left;
        Out->Height = Info.rcMonitor.bottom - Info.rcMonitor.top;
        Out->Primary = (Info.dwFlags & MONITORINFOF_PRIMARY) != 0;
        if (GlobalUi.GetDpiForMonitor != NULL)
        {
                GlobalUi.GetDpiForMonitor(Handle, 0, &DpiX, &DpiY); // MDT_EFFECTIVE_DPI
        }
        Out->DpiX = DpiX;
        Out->DpiY = DpiY;
        memset(&Mode, 0, sizeof(Mode));
        Mode.dmSize = sizeof(Mode);
        if (EnumDisplaySettingsA(Info.szDevice, ENUM_CURRENT_SETTINGS, &Mode))
        {
                Out->RefreshRate = Mode.dmDisplayFrequency;
        }
        return true;
}

static BOOL CALLBACK UiMonitorEnumProc(HMONITOR Handle, HDC Dc, LPRECT Rect, LPARAM Param)
{
        UiState* State = (UiState*)Param;

        (void)Dc;
        (void)Rect;
        if (State->MonitorCount >= UI_MAX_MONITORS)
        {
                return FALSE;
        }
        State->Monitors[State->MonitorCount] = Handle;
        State->MonitorCount++;
        return TRUE;
}

static void UiRefreshMonitors()
{
        GlobalUi.MonitorCount = 0;
        EnumDisplayMonitors(NULL, NULL, UiMonitorEnumProc, (LPARAM)&GlobalUi);
}

static Bool UiPrimaryMonitor(UiMonitor* Out)
{
        U32 I;

        if (GlobalUi.MonitorCount == 0)
        {
                UiRefreshMonitors();
        }
        for (I = 0; I < GlobalUi.MonitorCount; I++)
        {
                UiMonitor Probe;

                if (UiFillMonitor(GlobalUi.Monitors[I], &Probe) && Probe.Primary)
                {
                        *Out = Probe;
                        return true;
                }
        }
        return GlobalUi.MonitorCount > 0 && UiFillMonitor(GlobalUi.Monitors[0], Out);
}

/* Resolve a monitor by index (-1 -> the monitor the window is on, primary
* as the last resort). */
static Bool UiResolveMonitor(const UiWindow* Window, I32 Monitor, UiMonitor* Out)
{
        if (Monitor >= 0)
        {
                return Ui_GetMonitor(Monitor, Out);
        }
        if (Window != NULL && Window->Handle != NULL)
        {
                return UiFillMonitor(MonitorFromWindow(Window->Handle, MONITOR_DEFAULTTONEAREST), Out);
        }
        return UiPrimaryMonitor(Out);
}

// Window class

static LRESULT CALLBACK UiWndProc(HWND Handle, UINT Message, WPARAM WParam, LPARAM LParam);

/* Grow a client rect to a window rect under the DPI of the window (or of the
 * monitor it will appear on before it exists); per-monitor v2 needs the ForDpi
 * variant or the decoration is computed at the wrong scale. */

static void UiAdjustRect(HWND Handle, DWORD Style, DWORD ExStyle, RECT* Rect)
{
        U32 Dpi = UI_DEFAULT_DPI;

        if (Handle != NULL && GlobalUi.GetDpiForWindow != NULL)
        {
                Dpi = GlobalUi.GetDpiForWindow(Handle);
        }
        else
        {
                UiMonitor Monitor;
                POINT TopLeft;

                TopLeft.x = Rect->left;
                TopLeft.y = Rect->top;
                if (MonitorFromPoint(TopLeft, MONITOR_DEFAULTTONEAREST) != NULL
                        && UiFillMonitor(MonitorFromPoint(TopLeft, MONITOR_DEFAULTTONEAREST), &Monitor))
                {
                        Dpi = Monitor.DpiX;
                }
                else if (UiPrimaryMonitor(&Monitor))
                {
                        Dpi = Monitor.DpiX;
                }
        }
        if (GlobalUi.AdjustWindowRectExForDpi != NULL)
        {
                GlobalUi.AdjustWindowRectExForDpi(Rect, Style, FALSE, ExStyle, Dpi);
                return;
        }
        AdjustWindowRectEx(Rect, Style, FALSE, ExStyle);
}

static Bool UiEnsureClass()
{
        WNDCLASSEXW Wc;

        if (GlobalUi.ClassRegistered)
        {
                return true;
        }
        memset(&Wc, 0, sizeof(Wc));
        Wc.cbSize = sizeof(Wc);
        Wc.style = CS_OWNDC | CS_DBLCLKS;
        Wc.lpfnWndProc = UiWndProc;
        Wc.hInstance = GetModuleHandleA(NULL);
        Wc.hCursor = GlobalUi.Cursors[UiCursorArrow];
        Wc.lpszClassName = UI_CLASS_NAME;
        if (RegisterClassExW(&Wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
                return false;
        }
        GlobalUi.ClassRegistered = 1;
        return true;
}

// Module lifetime

static void UiApplyDpiAwareness()
{
        HMODULE User32 = GetModuleHandleA("user32.dll");
        BOOL(*SetContext)(void* Context);

        if (User32 == NULL)
        {
                return;
        }
        SetContext = (BOOL(*)(void*))(UPointer)GetProcAddress(User32, "SetProcessDpiAwarenessContext");
        if (SetContext != NULL && SetContext(UI_DPI_PER_MONITOR_V2))
        {
                return;
        }
        SetProcessDPIAware();
}

Bool Ui_Initialize(const UiParams* Params)
{
        MemoryGpParams GpParams;
        HMODULE User32;
        HMODULE Shcore;
        U32 Cursor;

        if (GlobalUi.Initialized)
        {
                return true;
        }
        if (!Memory_IsInitialized())
        {
                return false;
        }
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = (Params && Params->Name) ? Params->Name : "ui";
        GlobalUi.Gp = MemoryGp_Create(&GpParams);
        if (GlobalUi.Gp == NULL)
        {
                return false;
        }
        UiApplyDpiAwareness();
        User32 = GetModuleHandleA("user32.dll");
        if (User32 != NULL)
        {
                GlobalUi.GetDpiForWindow = (UiGetDpiForWindowFn)(UPointer)GetProcAddress(User32, "GetDpiForWindow");
                GlobalUi.AdjustWindowRectExForDpi = (UiAdjustRectForDpiFn)(UPointer)GetProcAddress(User32, "AdjustWindowRectExForDpi");
        }
        Shcore = LoadLibraryA("shcore.dll");
        if (Shcore != NULL)
        {
                GlobalUi.Shcore = Shcore;
                GlobalUi.GetDpiForMonitor = (UiGetDpiForMonitorFn)(UPointer)GetProcAddress(Shcore, "GetDpiForMonitor");
        }
        for (Cursor = 0; Cursor < UiCursorCount; Cursor++)
        {
                if (UiCursorNames[Cursor] != NULL)
                {
                        GlobalUi.Cursors[Cursor] = LoadCursorA(NULL, UiCursorNames[Cursor]);
                }
        }
        GlobalUi.Quit = 0;
        GlobalUi.FrameCallback = NULL; // a stale callback from a previous session must not fire
        GlobalUi.FrameCallbackData = NULL;
        GlobalUi.InFrameCallback = 0;
        GlobalUi.Initialized = 1;
        return true;
}

void Ui_Shutdown()
{
        if (!GlobalUi.Initialized)
        {
                return;
        }
        MemoryGp_Destroy(GlobalUi.Gp);
        GlobalUi.Gp = NULL;
        GlobalUi.MonitorCount = 0;
        GlobalUi.ClassRegistered = 0;
        GlobalUi.Quit = 0;
        GlobalUi.GetDpiForWindow = NULL;
        GlobalUi.GetDpiForMonitor = NULL;
        GlobalUi.AdjustWindowRectExForDpi = NULL;
        if (GlobalUi.Shcore != NULL)
        {
                FreeLibrary(GlobalUi.Shcore);
                GlobalUi.Shcore = NULL;
        }
        memset(GlobalUi.Cursors, 0, sizeof(GlobalUi.Cursors));
        GlobalUi.Initialized = 0;
}

Bool Ui_IsInitialized()
{
        return GlobalUi.Initialized != 0;
}

Bool Ui_ShouldQuit()
{
        return GlobalUi.Quit != 0;
}

// Message pump

static void UiPumpOnce()
{
        MSG Msg;

        while (PeekMessageW(&Msg, NULL, 0, 0, PM_REMOVE))
        {
                if (Msg.message == WM_QUIT)
                {
                        GlobalUi.Quit = 1; // recorded, not dispatched: see Ui_ShouldQuit
                        continue;
                }
                TranslateMessage(&Msg); // WM_CHAR is only produced from WM_KEYDOWN by this call
                DispatchMessageW(&Msg);
        }
}

void Ui_PollEvents()
{
        UiPumpOnce();
}

void Ui_WaitEvents(U32 Milliseconds)
{
        U64 Deadline;

        UiPumpOnce();
        if (Milliseconds == UI_WAIT_INFINITE)
        {
                for (;;)
                {
                        WaitMessage();
                        UiPumpOnce();
                        if (GlobalUi.Quit)
                        {
                                return;
                        }
                }
        }
        Deadline = GetTickCount64() + Milliseconds;
        for (;;)
        {
                U64 Now = GetTickCount64();
                U32 Remaining;

                if (Now >= Deadline)
                {
                        return;
                }
                Remaining = (U32)(Deadline - Now);
                if (MsgWaitForMultipleObjectsEx(0, NULL, Remaining, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_TIMEOUT)
                {
                        return;
                }
                UiPumpOnce();
        }
}

// Frame callback of the modal move / size loop (see Ui_SetFrameCallback).

void Ui_SetFrameCallback(UiFrameFn Callback, void* UserData)
{
        GlobalUi.FrameCallback = Callback;
        GlobalUi.FrameCallbackData = UserData;
}

// Window procedure

static LRESULT CALLBACK UiWndProc(HWND Handle, UINT Message, WPARAM WParam, LPARAM LParam)
{
        UiWindow* Window = (UiWindow*)GetWindowLongPtrA(Handle, GWLP_USERDATA);
        UiEvent Event;
        RECT* Rect;
        POINT Point;
        U32 Code;
        U32 Key;

        switch (Message)
        {
        case WM_NCCREATE:
                SetWindowLongPtrA(Handle, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)LParam)->lpCreateParams);
                return DefWindowProcW(Handle, Message, WParam, LParam);
        case WM_CLOSE:
                if (Window != NULL)
                {
                        Window->ShouldClose = true;
                        UiSendSimple(Window, UiEventWindowClose);
                }
                return 0;
        case WM_NCDESTROY:
                if (Window != NULL)
                {
                        Window->Handle = NULL;
                }
                return DefWindowProcW(Handle, Message, WParam, LParam);
        case WM_SIZE:
                memset(&Event, 0, sizeof(Event));
                Event.Width = GET_X_LPARAM(LParam);
                Event.Height = GET_Y_LPARAM(LParam);
                UiSend(Window, UiEventWindowResize, &Event);
                if (WParam == SIZE_MINIMIZED)
                {
                        UiSendSimple(Window, UiEventWindowMinimize);
                }
                else if (WParam == SIZE_MAXIMIZED)
                {
                        UiSendSimple(Window, UiEventWindowMaximize);
                }
                else if (WParam == SIZE_RESTORED)
                {
                        UiSendSimple(Window, UiEventWindowRestore);
                }
                return 0;
        case WM_MOVE:
                memset(&Event, 0, sizeof(Event));
                Event.X = GET_X_LPARAM(LParam);
                Event.Y = GET_Y_LPARAM(LParam);
                UiSend(Window, UiEventWindowMove, &Event);
                return 0;
        case WM_SETFOCUS:
                UiSendSimple(Window, UiEventWindowFocus);
                return 0;
        case WM_KILLFOCUS:
                if (GetCapture() == Handle)
                {
                        ReleaseCapture(); // a lost focus also ends any drag: the up never arrives
                }
                UiSendSimple(Window, UiEventWindowBlur);
                return 0;
        case WM_ENTERSIZEMOVE:
                // the title bar / border drag runs a hidden modal loop:
                // DispatchMessage does not return until the drag ends, so a
                // timer keeps the frame callback (and rendering) alive
                SetTimer(Handle, UI_MODAL_TIMER, UI_MODAL_TIMER_MS, NULL);
                return 0;
        case WM_EXITSIZEMOVE:
                KillTimer(Handle, UI_MODAL_TIMER);
                return 0;
        case WM_TIMER:
                if (WParam == UI_MODAL_TIMER && GlobalUi.FrameCallback != NULL && !GlobalUi.InFrameCallback)
                {
                        GlobalUi.InFrameCallback = 1;
                        GlobalUi.FrameCallback(GlobalUi.FrameCallbackData);
                        GlobalUi.InFrameCallback = 0;
                }
                return 0;
        case WM_DISPLAYCHANGE:
                UiRefreshMonitors(); // hotplug / resolution change invalidates the cached list
                return 0;
        case WM_DPICHANGED:
                Rect = (RECT*)LParam;
                SetWindowPos(Handle, NULL, Rect->left, Rect->top, Rect->right - Rect->left, Rect->bottom - Rect->top, SWP_NOZORDER | SWP_NOACTIVATE);
                memset(&Event, 0, sizeof(Event));
                Event.Dpi = HIWORD(WParam);
                Event.Width = Rect->right - Rect->left;
                Event.Height = Rect->bottom - Rect->top;
                UiSend(Window, UiEventWindowDpiChange, &Event);
                return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
                memset(&Event, 0, sizeof(Event));
                Event.Key = (U32)WParam;
                Event.Repeat = (HIWORD(LParam) & KF_REPEAT) != 0;
                UiSend(Window, UiEventKeyDown, &Event);
                break; // system keys still reach DefWindowProc (menu tracking)
        case WM_KEYUP:
        case WM_SYSKEYUP:
                memset(&Event, 0, sizeof(Event));
                Event.Key = (U32)WParam;
                UiSend(Window, UiEventKeyUp, &Event);
                break;
        case WM_CHAR:
                if (Window == NULL)
                {
                        return 0;
                }
                Code = (U32)WParam;
                if (Code >= 0xD800 && Code <= 0xDBFF)
                {
                        Window->PendingSurrogate = Code;
                        return 0;
                }
                if (Code >= 0xDC00 && Code <= 0xDFFF)
                {
                        if (Window->PendingSurrogate == 0)
                        {
                                return 0;
                        }
                        Code = 0x10000 + ((Window->PendingSurrogate - 0xD800) << 10) + (Code - 0xDC00);
                        Window->PendingSurrogate = 0;
                }
                else
                {
                        Window->PendingSurrogate = 0;
                }
                if (Code < 0x20 && Code != 0x0D && Code != 0x08 && Code != 0x09)
                {
                        return 0; // control codes (Ctrl+letter) are shortcuts, not text
                }
                if (Code == 0x7F)
                {
                        return 0;
                }
                memset(&Event, 0, sizeof(Event));
                Event.Key = Code;
                UiSend(Window, UiEventCharacter, &Event);
                return 0;
        case WM_MOUSEMOVE:
                memset(&Event, 0, sizeof(Event));
                Event.X = GET_X_LPARAM(LParam);
                Event.Y = GET_Y_LPARAM(LParam);
                UiSend(Window, UiEventMouseMove, &Event);
                return 0;
        case WM_LBUTTONDOWN:
                SetCapture(Handle); // drags keep their up event even outside the window
                UiSendMouseButton(Window, UiEventMouseDown, VK_LBUTTON, LParam);
                return 0;
        case WM_LBUTTONUP:
                if (GetCapture() == Handle)
                {
                        ReleaseCapture();
                }
                UiSendMouseButton(Window, UiEventMouseUp, VK_LBUTTON, LParam);
                return 0;
        case WM_LBUTTONDBLCLK:
                // CS_DBLCLKS replaces the second press message, so this is a
                // press too: the down state and the edge must both fire
                UiSendMouseButton(Window, UiEventMouseDown, VK_LBUTTON, LParam);
                UiSendMouseButton(Window, UiEventMouseDoubleClick, VK_LBUTTON, LParam);
                return 0;
        case WM_RBUTTONDOWN:
                SetCapture(Handle);
                UiSendMouseButton(Window, UiEventMouseDown, VK_RBUTTON, LParam);
                return 0;
        case WM_RBUTTONUP:
                if (GetCapture() == Handle)
                {
                        ReleaseCapture();
                }
                UiSendMouseButton(Window, UiEventMouseUp, VK_RBUTTON, LParam);
                return 0;
        case WM_RBUTTONDBLCLK:
                UiSendMouseButton(Window, UiEventMouseDown, VK_RBUTTON, LParam);
                UiSendMouseButton(Window, UiEventMouseDoubleClick, VK_RBUTTON, LParam);
                return 0;
        case WM_MBUTTONDOWN:
                SetCapture(Handle);
                UiSendMouseButton(Window, UiEventMouseDown, VK_MBUTTON, LParam);
                return 0;
        case WM_MBUTTONUP:
                if (GetCapture() == Handle)
                {
                        ReleaseCapture();
                }
                UiSendMouseButton(Window, UiEventMouseUp, VK_MBUTTON, LParam);
                return 0;
        case WM_MBUTTONDBLCLK:
                UiSendMouseButton(Window, UiEventMouseDown, VK_MBUTTON, LParam);
                UiSendMouseButton(Window, UiEventMouseDoubleClick, VK_MBUTTON, LParam);
                return 0;
        case WM_XBUTTONDOWN:
                SetCapture(Handle);
                Key = (GET_XBUTTON_WPARAM(WParam) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
                UiSendMouseButton(Window, UiEventMouseDown, Key, LParam);
                return TRUE;
        case WM_XBUTTONUP:
                if (GetCapture() == Handle)
                {
                        ReleaseCapture();
                }
                Key = (GET_XBUTTON_WPARAM(WParam) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
                UiSendMouseButton(Window, UiEventMouseUp, Key, LParam);
                return TRUE;
        case WM_XBUTTONDBLCLK:
                Key = (GET_XBUTTON_WPARAM(WParam) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
                UiSendMouseButton(Window, UiEventMouseDown, Key, LParam);
                UiSendMouseButton(Window, UiEventMouseDoubleClick, Key, LParam);
                return TRUE;
        case WM_MOUSEWHEEL:
                memset(&Event, 0, sizeof(Event));
                Event.WheelDelta = GET_WHEEL_DELTA_WPARAM(WParam);
                Point.x = GET_X_LPARAM(LParam);
                Point.y = GET_Y_LPARAM(LParam);
                if (Window != NULL && ScreenToClient(Handle, &Point))
                {
                        Event.X = Point.x;
                        Event.Y = Point.y;
                }
                UiSend(Window, UiEventMouseWheel, &Event);
                return 0;
        case WM_SETCURSOR:
                if (LOWORD(LParam) == HTCLIENT)
                {
                        if (Window != NULL && Window->Cursor != UiCursorHidden)
                        {
                                SetCursor(GlobalUi.Cursors[Window->Cursor]);
                        }
                        else
                        {
                                SetCursor(NULL);
                        }
                        return TRUE;
                }
                return DefWindowProcW(Handle, Message, WParam, LParam);
                break;
        case WM_GETMINMAXINFO:
        {
                MINMAXINFO* Info = (MINMAXINFO*)LParam;

                if (Window != NULL && (Window->MinWidth > 0 || Window->MinHeight > 0))
                {
                        RECT Track;
                        DWORD Style = (DWORD)GetWindowLongPtrA(Handle, GWL_STYLE);
                        DWORD ExStyle = (DWORD)GetWindowLongPtrA(Handle, GWL_EXSTYLE);

                        Track.left = 0;
                        Track.top = 0;
                        Track.right = Window->MinWidth;
                        Track.bottom = Window->MinHeight;
                        UiAdjustRect(Handle, Style, ExStyle, &Track);
                        if (Window->MinWidth > 0)
                        {
                                Info->ptMinTrackSize.x = Track.right - Track.left;
                        }
                        if (Window->MinHeight > 0)
                        {
                                Info->ptMinTrackSize.y = Track.bottom - Track.top;
                        }
                }
                return 0;
        }
        case WM_DROPFILES:
        {
                HDROP Drop = (HDROP)WParam;
                UINT Count = DragQueryFileW(Drop, 0xFFFFFFFF, NULL, 0);
                UINT I;
                ISize Total = 0;
                STR* Files = NULL;
                C8* Buffer = NULL;

                if (Count > 0 && Window != NULL)
                {
                        Files = (STR*)MemoryGp_Alloc(GlobalUi.Gp, (ISize)sizeof(STR) * (ISize)Count, MemoryTagEngine);
                        for (I = 0; I < Count; I++)
                        {
                                Total += (ISize)DragQueryFileW(Drop, I, NULL, 0) * 3 + 1; // wide to UTF-8 can triple
                        }
                        if (Total > 0)
                        {
                                Buffer = (C8*)MemoryGp_Alloc(GlobalUi.Gp, Total, MemoryTagEngine);
                        }
                }
                if (Files != NULL && Buffer != NULL)
                {
                        C8* Cursor = Buffer;

                        for (I = 0; I < Count; I++)
                        {
                                WCHAR Wide[1024];
                                UINT Length = DragQueryFileW(Drop, I, Wide, (UINT)(sizeof(Wide) / sizeof(Wide[0])));
                                int Bytes = 0;

                                if (Length > (UINT)(sizeof(Wide) / sizeof(Wide[0])) - 1)
                                {
                                        Length = (UINT)(sizeof(Wide) / sizeof(Wide[0])) - 1; // a truncated path stays NUL-terminated
                                }
                                Wide[Length] = L'\0';
                                Files[I] = Cursor;
                                Cursor[0] = '\0'; // an undecodable drop reads as empty, the rest still lands
                                Bytes = WideCharToMultiByte(CP_UTF8, 0, Wide, -1, Cursor, (int)(Total - (Cursor - Buffer)), NULL, NULL);
                                if (Bytes > 0)
                                {
                                        Cursor += Bytes;
                                }
                        }
                        memset(&Event, 0, sizeof(Event));
                        Event.FileCount = Count;
                        Event.Files = Files;
                        UiSend(Window, UiEventFilesDrop, &Event);
                }
                if (Files != NULL)
                {
                        MemoryGp_Free(GlobalUi.Gp, Files);
                }
                if (Buffer != NULL)
                {
                        MemoryGp_Free(GlobalUi.Gp, Buffer);
                }
                DragFinish(Drop);
                return 0;
        }
        case WM_ERASEBKGND:
                return 1;
        default:
                break;
        }
        return DefWindowProcW(Handle, Message, WParam, LParam);
}

// Windows

// The class is registered Unicode, so the title must be wide on creation.

static HWND UiCreateWindowHandle(DWORD ExStyle, DWORD Style, int X, int Y, int Width, int Height, const UiWindowParams* Params, UiWindow* Window)
{
        STR Title = (Params->Title != NULL) ? Params->Title : "Phosphor";
        WCHAR StackTitle[256];
        WCHAR* WideTitle;
        HWND Handle;
        int Length;

        Length = MultiByteToWideChar(CP_ACP, 0, Title, -1, NULL, 0);
        if (Length < 1)
        {
                return NULL;
        }
        WideTitle = StackTitle;
        if ((SIZE_T)Length > sizeof(StackTitle) / sizeof(StackTitle[0]))
        {
                WideTitle = (WCHAR*)MemoryGp_Alloc(GlobalUi.Gp, (ISize)sizeof(WCHAR) * (ISize)Length, MemoryTagEngine);
                if (WideTitle == NULL)
                {
                        return NULL;
                }
        }
        if (MultiByteToWideChar(CP_ACP, 0, Title, -1, WideTitle, Length) != Length)
        {
                if (WideTitle != StackTitle)
                {
                        MemoryGp_Free(GlobalUi.Gp, WideTitle);
                }
                return NULL;
        }
        Handle = CreateWindowExW(ExStyle, UI_CLASS_NAME, WideTitle, Style, X, Y, Width, Height,
                (Params->Owner != NULL) ? Params->Owner->Handle : NULL, NULL, GetModuleHandleA(NULL), Window);
        if (WideTitle != StackTitle)
        {
                MemoryGp_Free(GlobalUi.Gp, WideTitle);
        }
        return Handle;
}

UiWindow* UiWindow_Create(const UiWindowParams* Params)
{
        UiWindow* Window;
        DWORD Style;
        DWORD ExStyle;
        RECT Rect;
        Bool UseDefaultPosition;
        I32 X;
        I32 Y;
        HWND Handle;

        if (!GlobalUi.Initialized || Params == NULL || Params->Width <= 0 || Params->Height <= 0)
        {
                return NULL;
        }
        if (!UiEnsureClass())
        {
                return NULL;
        }
        Window = (UiWindow*)MemoryGp_Alloc(GlobalUi.Gp, (ISize)sizeof(UiWindow), MemoryTagEngine);
        if (Window == NULL)
        {
                return NULL;
        }
        memset(Window, 0, sizeof(UiWindow));
        Style = WS_POPUP;
        if ((Params->Flags & UiWindowFlagBorderless) == 0)
        {
                Style = WS_CAPTION | WS_SYSMENU;
                if (Params->Flags & UiWindowFlagResizable)
                {
                        Style |= WS_THICKFRAME;
                }
                if (Params->Flags & UiWindowFlagMinimizeButton)
                {
                        Style |= WS_MINIMIZEBOX;
                }
                if (Params->Flags & UiWindowFlagMaximizeButton)
                {
                        Style |= WS_MAXIMIZEBOX;
                }
        }
        ExStyle = 0;
        if (Params->Flags & UiWindowFlagTopmost)
        {
                ExStyle |= WS_EX_TOPMOST;
        }
        if (Params->Flags & UiWindowFlagToolWindow)
        {
                ExStyle |= WS_EX_TOOLWINDOW;
        }
        if (Params->Flags & UiWindowFlagAcceptFiles)
        {
                ExStyle |= WS_EX_ACCEPTFILES;
        }
        X = Params->X;
        Y = Params->Y;
        if (X == UI_WINDOW_DEFAULT)
        {
                X = 0;
        }
        if (Y == UI_WINDOW_DEFAULT)
        {
                Y = 0;
        }
        UseDefaultPosition = false;
        if ((Params->X == UI_WINDOW_DEFAULT) && (Params->Y == UI_WINDOW_DEFAULT))
        {
                if (Style & WS_POPUP)
                {
                        X = 0;
                        Y = 0;
                }
                else
                {
                        UseDefaultPosition = true;
                }
        }
        Rect.left = 0;
        Rect.top = 0;
        Rect.right = Params->Width;
        Rect.bottom = Params->Height;
        Rect.left = UseDefaultPosition ? 0 : X; // the monitor lookup below wants the future position
        Rect.top = UseDefaultPosition ? 0 : Y;
        UiAdjustRect(NULL, Style, ExStyle, &Rect);
        Handle = UiCreateWindowHandle(ExStyle, Style,
                UseDefaultPosition ? CW_USEDEFAULT : (int)Rect.left, UseDefaultPosition ? 0 : (int)Rect.top,
                (int)(Rect.right - Rect.left), (int)(Rect.bottom - Rect.top), Params, Window);
        if (Handle == NULL)
        {
                MemoryGp_Free(GlobalUi.Gp, Window);
                return NULL;
        }
        Window->Handle = Handle;
        Window->Style = Style;
        Window->ExStyle = ExStyle;
        Window->MinWidth = Params->MinWidth;
        Window->MinHeight = Params->MinHeight;
        Window->EventFn = Params->EventFn;
        Window->UserData = Params->UserData;
        Window->Cursor = UiCursorArrow;
        ShowWindow(Handle, (Params->Flags & UiWindowFlagHidden) ? SW_HIDE : SW_SHOW);
        if (Params->Flags & UiWindowFlagFullscreen)
        {
                UiWindow_SetFullscreen(Window, Params->Monitor);
        }
        return Window;
}

Bool UiWindow_Destroy(UiWindow* Window)
{
        if (Window == NULL)
        {
                return false;
        }
        if (Window->Handle != NULL)
        {
                DestroyWindow(Window->Handle);
        }
        Window->ShouldClose = false;
        return MemoryGp_Free(GlobalUi.Gp, Window);
}

Bool UiWindow_ShouldClose(const UiWindow* Window)
{
        return Window != NULL && Window->ShouldClose;
}

void UiWindow_RequestClose(UiWindow* Window)
{
        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        SendMessageA(Window->Handle, WM_CLOSE, 0, 0);
}

void UiWindow_SetEventCallback(UiWindow* Window, UiEventFn EventFn)
{
        if (Window == NULL)
        {
                return;
        }
        Window->EventFn = EventFn;
}

void UiWindow_SetUserData(UiWindow* Window, void* UserData)
{
        if (Window == NULL)
        {
                return;
        }
        Window->UserData = UserData;
}

void* UiWindow_GetUserData(const UiWindow* Window)
{
        return (Window != NULL) ? Window->UserData : NULL;
}

void UiWindow_SetTitle(UiWindow* Window, STR Title)
{
        WCHAR Wide[256];
        int Length;

        if (Window == NULL || Window->Handle == NULL || Title == NULL)
        {
                return;
        }
        Length = MultiByteToWideChar(CP_UTF8, 0, Title, -1, Wide, (int)(sizeof(Wide) / sizeof(Wide[0])));
        if (Length > 0)
        {
                SetWindowTextW(Window->Handle, Wide);
        }
}

void UiWindow_Show(UiWindow* Window)
{
        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        ShowWindow(Window->Handle, SW_SHOW);
}

void UiWindow_Hide(UiWindow* Window)
{
        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        ShowWindow(Window->Handle, SW_HIDE);
}

void UiWindow_Minimize(UiWindow* Window)
{
        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        ShowWindow(Window->Handle, SW_MINIMIZE);
}

void UiWindow_Maximize(UiWindow* Window)
{
        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        ShowWindow(Window->Handle, SW_MAXIMIZE);
}

void UiWindow_Restore(UiWindow* Window)
{
        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        ShowWindow(Window->Handle, SW_RESTORE);
}

void UiWindow_Focus(UiWindow* Window)
{
        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        SetForegroundWindow(Window->Handle);
        SetFocus(Window->Handle);
}

void UiWindow_SetPosition(UiWindow* Window, I32 X, I32 Y)
{
        RECT Rect;
        DWORD Style;
        DWORD ExStyle;

        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        Style = (DWORD)GetWindowLongPtrA(Window->Handle, GWL_STYLE);
        ExStyle = (DWORD)GetWindowLongPtrA(Window->Handle, GWL_EXSTYLE);
        Rect.left = X;
        Rect.top = Y;
        Rect.right = 1;
        Rect.bottom = 1;
        UiAdjustRect(Window->Handle, Style, ExStyle, &Rect);
        SetWindowPos(Window->Handle, NULL, Rect.left, Rect.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

void UiWindow_GetPosition(const UiWindow* Window, I32* X, I32* Y)
{
        POINT Point;

        if (X != NULL)
        {
                *X = 0;
        }
        if (Y != NULL)
        {
                *Y = 0;
        }
        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        Point.x = 0;
        Point.y = 0;
        if (ClientToScreen(Window->Handle, &Point))
        {
                if (X != NULL)
                {
                        *X = Point.x;
                }
                if (Y != NULL)
                {
                        *Y = Point.y;
                }
        }
}

void UiWindow_SetSize(UiWindow* Window, I32 Width, I32 Height)
{
        RECT Rect;
        DWORD Style;
        DWORD ExStyle;

        if (Window == NULL || Window->Handle == NULL || Width <= 0 || Height <= 0)
        {
                return;
        }
        Style = (DWORD)GetWindowLongPtrA(Window->Handle, GWL_STYLE);
        ExStyle = (DWORD)GetWindowLongPtrA(Window->Handle, GWL_EXSTYLE);
        Rect.left = 0;
        Rect.top = 0;
        Rect.right = Width;
        Rect.bottom = Height;
        UiAdjustRect(Window->Handle, Style, ExStyle, &Rect);
        SetWindowPos(Window->Handle, NULL, 0, 0, Rect.right - Rect.left, Rect.bottom - Rect.top, SWP_NOMOVE | SWP_NOZORDER);
}

static void UiWindow_GetClientRect(const UiWindow* Window, I32* Width, I32* Height)
{
        RECT Rect;

        if (Width != NULL)
        {
                *Width = 0;
        }
        if (Height != NULL)
        {
                *Height = 0;
        }
        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        Rect.left = 0;
        Rect.top = 0;
        Rect.right = 0;
        Rect.bottom = 0;
        if (GetClientRect(Window->Handle, &Rect))
        {
                if (Width != NULL)
                {
                        *Width = Rect.right - Rect.left;
                }
                if (Height != NULL)
                {
                        *Height = Rect.bottom - Rect.top;
                }
        }
}

void UiWindow_GetSize(const UiWindow* Window, I32* Width, I32* Height)
{
        UiWindow_GetClientRect(Window, Width, Height);
}

void UiWindow_GetFramebufferSize(const UiWindow* Window, I32* Width, I32* Height)
{
        UiWindow_GetClientRect(Window, Width, Height);
}

Bool UiWindow_SetFullscreen(UiWindow* Window, I32 Monitor)
{
        UiMonitor Target;

        if (Window == NULL || Window->Handle == NULL)
        {
                return false;
        }
        if (Window->Fullscreen)
        {
                return true;
        }
        if (!UiResolveMonitor(Window, Monitor, &Target))
        {
                return false;
        }
        Window->Restore.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(Window->Handle, &Window->Restore);
        SetWindowLongPtrA(Window->Handle, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(Window->Handle, HWND_TOP, Target.X, Target.Y, Target.Width, Target.Height, SWP_FRAMECHANGED);
        Window->Fullscreen = true;
        return true;
}

Bool UiWindow_ExitFullscreen(UiWindow* Window)
{
        DWORD Style;

        if (Window == NULL || Window->Handle == NULL)
        {
                return false;
        }
        if (!Window->Fullscreen)
        {
                return true;
        }
        Style = (DWORD)GetWindowLongPtrA(Window->Handle, GWL_STYLE);
        SetWindowLongPtrA(Window->Handle, GWL_STYLE, Window->Style | (Style & WS_VISIBLE));
        SetWindowPlacement(Window->Handle, &Window->Restore);
        SetWindowPos(Window->Handle, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        Window->Fullscreen = false;
        return true;
}

Bool UiWindow_IsFullscreen(const UiWindow* Window)
{
        return Window != NULL && Window->Fullscreen;
}

void UiWindow_SetTopmost(UiWindow* Window, Bool Topmost)
{
        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        SetWindowPos(Window->Handle, Topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
}

void UiWindow_SetResizable(UiWindow* Window, Bool Resizable)
{
        DWORD Style;

        if (Window == NULL || Window->Handle == NULL)
        {
                return;
        }
        Style = (DWORD)GetWindowLongPtrA(Window->Handle, GWL_STYLE);
        if (Resizable)
        {
                Style |= (DWORD)WS_THICKFRAME | (DWORD)WS_MAXIMIZEBOX;
        }
        else
        {
                Style &= ~((DWORD)WS_THICKFRAME | (DWORD)WS_MAXIMIZEBOX);
        }
        SetWindowLongPtrA(Window->Handle, GWL_STYLE, Style);
        SetWindowPos(Window->Handle, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
}

void UiWindow_SetCursor(UiWindow* Window, U32 Cursor)
{
        if (Window == NULL || Cursor >= UiCursorCount)
        {
                return;
        }
        Window->Cursor = Cursor;
}

U32 UiWindow_GetDpi(const UiWindow* Window)
{
        if (Window == NULL || Window->Handle == NULL)
        {
                return 0;
        }
        if (GlobalUi.GetDpiForWindow != NULL)
        {
                return GlobalUi.GetDpiForWindow(Window->Handle);
        }
        return UI_DEFAULT_DPI;
}

Bool UiWindow_GetMonitor(const UiWindow* Window, UiMonitor* Out)
{
        if (Window == NULL || Window->Handle == NULL)
        {
                return false;
        }
        return UiFillMonitor(MonitorFromWindow(Window->Handle, MONITOR_DEFAULTTONEAREST), Out);
}

void* UiWindow_GetHandle(const UiWindow* Window)
{
        return (Window != NULL) ? (void*)Window->Handle : NULL;
}

// Monitors

U32 Ui_GetMonitorCount()
{
        UiRefreshMonitors();
        return GlobalUi.MonitorCount;
}

Bool Ui_GetMonitor(I32 Index, UiMonitor* Out)
{
        if (Index < 0 || Out == NULL)
        {
                return false;
        }
        if (GlobalUi.MonitorCount == 0)
        {
                UiRefreshMonitors();
        }
        if ((U32)Index >= GlobalUi.MonitorCount)
        {
                return false;
        }
        return UiFillMonitor(GlobalUi.Monitors[Index], Out);
}

// Keyboard and mouse

// The keyboard focus is per thread: GetFocus() is nonzero exactly while one
// of the calling thread's windows owns it, which gates the global async key
// state on "the user is typing into us" without any state to drift.

static Bool UiThreadHasKeyboardFocus()
{
        return GetFocus() != NULL;
}

Bool Ui_IsKeyDown(U32 VirtualKey)
{
        return UiThreadHasKeyboardFocus() && (GetAsyncKeyState((int)VirtualKey) & 0x8000) != 0;
}

Bool Ui_IsMouseDown(U32 VirtualKey)
{
        return UiThreadHasKeyboardFocus() && (GetAsyncKeyState((int)VirtualKey) & 0x8000) != 0;
}

void Ui_GetMousePosition(I32* X, I32* Y)
{
        POINT Point;

        if (X != NULL)
        {
                *X = 0;
        }
        if (Y != NULL)
        {
                *Y = 0;
        }
        if (GetCursorPos(&Point))
        {
                if (X != NULL)
                {
                        *X = Point.x;
                }
                if (Y != NULL)
                {
                        *Y = Point.y;
                }
        }
}

Bool UiWindow_GetMousePosition(const UiWindow* Window, I32* X, I32* Y)
{
        POINT Point;

        if (X != NULL)
        {
                *X = 0;
        }
        if (Y != NULL)
        {
                *Y = 0;
        }
        if (Window == NULL || Window->Handle == NULL || !GetCursorPos(&Point))
        {
                return false;
        }
        if (!ScreenToClient(Window->Handle, &Point))
        {
                return false;
        }
        if (X != NULL)
        {
                *X = Point.x;
        }
        if (Y != NULL)
        {
                *Y = Point.y;
        }
        return true;
}

void Ui_SetCursorPosition(I32 X, I32 Y)
{
        SetCursorPos(X, Y);
}

void Ui_SetCursorVisible(Bool Visible)
{
        if (Visible)
        {
                while (ShowCursor(TRUE) < 0)
                {
                }
        }
        else
        {
                while (ShowCursor(FALSE) >= 0)
                {
                }
        }
}

// Clipboard

Bool Ui_SetClipboardText(STR Text)
{
        ISize Size;
        HGLOBAL Memory;
        C8* Data;
        Bool Ok;

        if (Text == NULL || !OpenClipboard(NULL))
        {
                return false;
        }
        Size = (ISize)strlen(Text) + 1;
        Memory = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)Size);
        if (Memory == NULL)
        {
                CloseClipboard();
                return false;
        }
        Data = (C8*)GlobalLock(Memory);
        if (Data == NULL)
        {
                GlobalFree(Memory);
                CloseClipboard();
                return false;
        }
        memcpy(Data, Text, (size_t)Size);
        GlobalUnlock(Memory);
        EmptyClipboard();
        Ok = SetClipboardData(CF_TEXT, Memory) != NULL; // the system owns Memory on success
        if (!Ok)
        {
                GlobalFree(Memory);
        }
        CloseClipboard();
        return Ok;
}

Bool Ui_GetClipboardText(MemoryGp* Gp, U32 Tag, C8** TextOut)
{
        HANDLE Data;
        C8* Source;
        ISize Size;
        C8* Buffer;

        if (TextOut != NULL)
        {
                *TextOut = NULL;
        }
        if (Gp == NULL || TextOut == NULL || !OpenClipboard(NULL))
        {
                return false;
        }
        Data = GetClipboardData(CF_TEXT);
        if (Data == NULL)
        {
                CloseClipboard();
                return false;
        }
        Source = (C8*)GlobalLock(Data);
        if (Source == NULL)
        {
                CloseClipboard();
                return false;
        }
        Size = (ISize)GlobalSize(Data);
        if (Size < 1)
        {
                Size = 1;
        }
        Buffer = (C8*)MemoryGp_Alloc(Gp, Size, Tag);
        if (Buffer != NULL)
        {
                memcpy(Buffer, Source, (size_t)Size);
                Buffer[Size - 1] = 0;
        }
        GlobalUnlock(Data);
        CloseClipboard();
        if (Buffer == NULL)
        {
                return false;
        }
        *TextOut = Buffer;
        return true;
}

// Message boxes

static DWORD UiMessageFlags(U32 Flags)
{
        DWORD Result = 0;

        switch (Flags & 0xFF)
        {
        case UiMessageOK:
                Result |= MB_OK;
                break;
        case UiMessageOKCancel:
                Result |= MB_OKCANCEL;
                break;
        case UiMessageYesNo:
                Result |= MB_YESNO;
                break;
        case UiMessageYesNoCancel:
                Result |= MB_YESNOCANCEL;
                break;
        case UiMessageRetryCancel:
                Result |= MB_RETRYCANCEL;
                break;
        default:
                Result |= MB_OK;
                break;
        }
        switch (Flags & 0xFF00)
        {
        case UiMessageIconInfo:
                Result |= MB_ICONINFORMATION;
                break;
        case UiMessageIconWarning:
                Result |= MB_ICONWARNING;
                break;
        case UiMessageIconError:
                Result |= MB_ICONERROR;
                break;
        default:
                break;
        }
        return Result;
}

U32 Ui_ShowMessage(STR Title, STR Text, U32 Flags)
{
        if (Title == NULL || Text == NULL)
        {
                return 0;
        }
        return (U32)MessageBoxA(NULL, Text, Title, UiMessageFlags(Flags));
}
