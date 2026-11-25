#pragma once

/*
        Central Ui Module

        Rules
        ================================================================================
        - Call Memory_Initialize() first, then Ui_Initialize(), from the main
                        thread. Ui_Shutdown() before Memory_Shutdown().
        - The whole module is main thread only: create windows, pump events and
                        call every other function from the thread that initialized it (the
                        Win32 rule for windows and message queues). Only the IsKeyDown /
                        IsMouseDown / GetMousePosition / SetCursorVisible helpers read
                        plain OS state and are safe from any thread.
        - OS windows are never destroyed behind the caller's back: the WM_CLOSE
                        path (title bar, taskbar, Alt+F4) only flags the window and emits
                        UiEventWindowClose. Destroying the OS window is always explicit
                        through UiWindow_Destroy.
        - Window objects live in one internal gp; UiWindow_Destroy returns them.
                        Destroying the module with windows alive leaks them to the memory
                        module's shutdown report.
        - Events are dispatched from Ui_PollEvents / Ui_WaitEvents, from window
                        functions that send messages (SetSize, SetFullscreen, ...) and from
                        inside Ui_ShowMessage (its nested OS loop); callbacks must assume
                        re-entry.
        - Failures never crash the process: functions return NULL / false / 0.
                        This module is silent; errors are not routed through the memory
                        module's report sink.

        Notes
        ================================================================================
        - Window size and position are client area values in pixels (the swapchain
                        size); the OS decoration is added on top internally. The framebuffer
                        size is the client size; WM_ERASEBKGND is suppressed so nothing but
                        the engine ever paints.
        - DPI awareness is requested at initialization (per-monitor v2, falling
                        back to whatever the OS allows). WM_DPICHANGED resizes the window to
                        the OS suggested rect and reports the new dpi; UiWindow_GetDpi
                        returns 96 where the OS cannot report one.
        - Key events carry Win32 virtual-key codes; UiEventCharacter carries
                        UTF-32 codepoints assembled from UTF-16 WM_CHAR pairs. Mouse events
                        carry VK_LBUTTON .. VK_XBUTTON2 in the same Key field. Wheel deltas
                        are raw OS deltas (multiples of WHEEL_DELTA, usually 120).
        - File drop paths are ANSI, allocated from the module allocator and valid
                        only inside the callback; they are gone when it returns.
        - The clipboard is ANSI CF_TEXT; Ui_GetClipboardText allocates from the
                        caller's gp with the given tag and is freed with MemoryGp_Free.
        - Monitors are enumerated on demand; at most UI_MAX_MONITORS are kept and
                        the rest are ignored. Ui_GetMonitorCount refreshes the cache,
                        Ui_GetMonitor and UiWindow_GetMonitor read it.
        - Every window class uses CS_OWNDC, which suits continuous Vulkan
                        presentation. The class is registered Unicode (RegisterClassExW), so
                        WM_CHAR delivers UTF-16 and the surrogate assembly in
                        UiEventCharacter is reachable. UiWindow_GetHandle exposes the raw
                        HWND for anything this module does not cover.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Ui\Ui.c); include Ui.h and link
                        Kernel.lib / import Kernel.dll.
*/

#include "../Memory/Memory.h"

// Timeout for Ui_WaitEvents: wait forever.
#define UI_WAIT_INFINITE 0xFFFFFFFFu

// Window position sentinel: X and Y both UI_WINDOW_DEFAULT pick an OS default.
#define UI_WINDOW_DEFAULT ((I32)0x80000000)

// Monitors kept by the module cache; more are ignored.
#define UI_MAX_MONITORS 32

// Opaque window handle, defined in Ui.c.
typedef struct UiWindow UiWindow;

// Monitor description, completed in the Monitors section.
typedef struct UiMonitor UiMonitor;

typedef struct UiParams
{
        STR Name; // optional, copied into memory reports ("ui" when NULL)
} UiParams;

/* Request DPI awareness (per-monitor v2 down to plain aware) and create the
* module's internal gp allocator. Returns false when the memory module is not
* initialized or the allocator cannot be created. Calling it again while
* initialized returns true without touching the state. */
Bool Ui_Initialize(const UiParams* Params);

/* Destroy the internal allocator (every window must be destroyed by now;
* survivors surface in the memory module's shutdown report). Safe to call
* twice. */
void Ui_Shutdown();

Bool Ui_IsInitialized();

/* True after any WM_QUIT arrived through the pump (external PostQuitMessage
* or PostThreadMessage). Ui_WaitEvents(UI_WAIT_INFINITE) also unblocks when
* this turns true; check it in the frame loop next to UiWindow_ShouldClose. */
Bool Ui_ShouldQuit();

// Message pump

/* Dispatch every pending message of the calling thread and return when the
* queue is empty (the per-frame call of a game loop). */
void Ui_PollEvents();

/* Block up to Milliseconds (UI_WAIT_INFINITE waits forever) for a message,
* dispatch it and every other pending message, then return. */
void Ui_WaitEvents(U32 Milliseconds);

/* Frame callback of the modal loop: while a window is dragged by its title
* bar or resized by its border, Windows runs a hidden modal message loop and
* Ui_PollEvents does not return until the drag ends. The module arms a timer
* for the duration and calls Callback roughly every 15 milliseconds from that
* loop, so rendering (and everything else that belongs to a frame) continues
* while the window is being moved or sized. The callback runs on the thread
* that pumps the messages, it is never entered recursively, and it must not
* call Ui_WaitEvents. Passing NULL clears it. */
typedef void (*UiFrameFn)(void* UserData);

void Ui_SetFrameCallback(UiFrameFn Callback, void* UserData);

// Events

enum
{
        UiEventWindowClose = 0, // WM_CLOSE arrived; the OS window is not destroyed, see Rules
        UiEventWindowResize = 1, // new client size (also fires on minimize / restore)
        UiEventWindowMove = 2, // new client top-left in screen coordinates
        UiEventWindowFocus = 3,
        UiEventWindowBlur = 4,
        UiEventWindowMinimize = 5,
        UiEventWindowMaximize = 6,
        UiEventWindowRestore = 7,
        UiEventWindowDpiChange = 8, // the window was resized to the suggested rect already
        UiEventKeyDown = 9, // Key holds a virtual-key code, Repeat flags autorepeat
        UiEventKeyUp = 10,
        UiEventCharacter = 11, // Key holds a UTF-32 codepoint
        UiEventMouseMove = 12,
        UiEventMouseDown = 13, // Key holds VK_LBUTTON .. VK_XBUTTON2
        UiEventMouseUp = 14,
        UiEventMouseWheel = 15, // WheelDelta is a raw OS delta, X/Y are client coordinates
        UiEventMouseDoubleClick = 16,
        UiEventFilesDrop = 17 // Files / FileCount valid only inside the callback
};

typedef struct UiEvent
{
        UiWindow* Window;
        U32 Type; // UiEventWindowXXX / UiEventKeyXXX / UiEventMouseXXX
        void* UserData; // the window's user data
        I32 X; // move: client X, mouse: client X, dpi: 0
        I32 Y; // move: client Y, mouse: client Y, dpi: 0
        I32 Width; // resize: client width, dpi: suggested width
        I32 Height; // resize: client height, dpi: suggested height
        U32 Key; // key: virtual-key code, character: codepoint, mouse: VK_LBUTTON...
        U32 Dpi; // dpi change: new dpi
        I32 WheelDelta; // mouse wheel: raw OS delta, a multiple of WHEEL_DELTA
        Bool Repeat; // key down: the message is an autorepeat of a held key
        U32 FileCount; // files drop: number of paths
        STR* Files; // files drop: ANSI paths, freed when the callback returns
} UiEvent;

typedef void (*UiEventFn)(const UiEvent* Event);

// Windows

enum
{
        UiWindowFlagResizable = 1U << 0, // thick sizing border; off also drops the maximize button
        UiWindowFlagMinimizeButton = 1U << 1,
        UiWindowFlagMaximizeButton = 1U << 2, // implies Resizable on screen
        UiWindowFlagTopmost = 1U << 3, // above every non-topmost window
        UiWindowFlagToolWindow = 1U << 4, // small title bar, hidden from the taskbar and alt-tab
        UiWindowFlagBorderless = 1U << 5, // no decoration (popup), still a windowed window
        UiWindowFlagHidden = 1U << 6, // create without showing
        UiWindowFlagAcceptFiles = 1U << 7, // drag-and-drop file paths as UiEventFilesDrop
        UiWindowFlagFullscreen = 1U << 8 // start borderless fullscreen on Params.Monitor
};

typedef struct UiWindowParams
{
        STR Title; // optional, "Phosphor" when NULL
        I32 X; // optional, client position, OS default when X and Y are UI_WINDOW_DEFAULT
        I32 Y;
        I32 Width; // required, the client (render) size in pixels, > 0
        I32 Height;
        I32 MinWidth; // optional, smallest client width, 0 -> unconstrained
        I32 MinHeight;
        I32 Monitor; // optional, fullscreen target monitor, -1 -> the monitor the window is on
        U32 Flags; // UiWindowFlagXXX
        UiWindow* Owner; // optional owner window (owned windows stay on top of it)
        UiEventFn EventFn; // optional event callback, settable later
        void* UserData; // optional, handed back in every event
} UiWindowParams;

/* Create a window with the given client size and show it (unless
* UiWindowFlagHidden). Returns NULL before initialization, for a NULL Params,
* for a non-positive size, or when the OS window or the module allocation
* fails. */
UiWindow* UiWindow_Create(const UiWindowParams* Params);

/* Destroy the OS window and return the module allocation. NULL-safe, returns
* false for a NULL window. */
Bool UiWindow_Destroy(UiWindow* Window);

// True after WM_CLOSE arrived (title bar, taskbar, Alt+F4 or RequestClose).
Bool UiWindow_ShouldClose(const UiWindow* Window);

/* Send WM_CLOSE: flags the window and emits UiEventWindowClose without
* destroying anything. */
void UiWindow_RequestClose(UiWindow* Window);

void UiWindow_SetEventCallback(UiWindow* Window, UiEventFn EventFn);
void UiWindow_SetUserData(UiWindow* Window, void* UserData);
void* UiWindow_GetUserData(const UiWindow* Window);

void UiWindow_SetTitle(UiWindow* Window, STR Title);

void UiWindow_Show(UiWindow* Window);
void UiWindow_Hide(UiWindow* Window);
void UiWindow_Minimize(UiWindow* Window);
void UiWindow_Maximize(UiWindow* Window);
void UiWindow_Restore(UiWindow* Window);
void UiWindow_Focus(UiWindow* Window);

/* Move the client area top-left to the given screen position. */
void UiWindow_SetPosition(UiWindow* Window, I32 X, I32 Y);

/* Client area top-left in screen coordinates; NULL arguments are skipped. */
void UiWindow_GetPosition(const UiWindow* Window, I32* X, I32* Y);

/* Resize the client (render) area. */
void UiWindow_SetSize(UiWindow* Window, I32 Width, I32 Height);

/* Client (render) area size; NULL arguments are skipped. */
void UiWindow_GetSize(const UiWindow* Window, I32* Width, I32* Height);

/* Same values as UiWindow_GetSize, named for swapchain creation. */
void UiWindow_GetFramebufferSize(const UiWindow* Window, I32* Width, I32* Height);

/* Switch to borderless fullscreen on the given monitor (-1 -> the monitor the
* window is on). The windowed placement is remembered for ExitFullscreen.
* Returns false for a NULL window, a bad monitor, or when already fullscreen
* without changing anything (true: switched or already fullscreen). */
Bool UiWindow_SetFullscreen(UiWindow* Window, I32 Monitor);

/* Return to the remembered windowed placement. Returns false for a NULL
* window or when not fullscreen (true: left fullscreen or already windowed). */
Bool UiWindow_ExitFullscreen(UiWindow* Window);

Bool UiWindow_IsFullscreen(const UiWindow* Window);

/* Keep the window above / below other topmost windows. */
void UiWindow_SetTopmost(UiWindow* Window, Bool Topmost);

/* Toggle the sizing border and the maximize button at runtime. */
void UiWindow_SetResizable(UiWindow* Window, Bool Resizable);

// Cursor shapes for UiWindow_SetCursor.
enum
{
        UiCursorArrow = 0,
        UiCursorTextInput = 1,
        UiCursorCross = 2,
        UiCursorWait = 3,
        UiCursorResizeAll = 4,
        UiCursorResizeNS = 5,
        UiCursorResizeEW = 6,
        UiCursorResizeNESW = 7,
        UiCursorResizeNWSE = 8,
        UiCursorHand = 9,
        UiCursorNotAllowed = 10,
        UiCursorHidden = 11, // no cursor while the pointer is inside the client area
        UiCursorCount = 12
};

/* Set the cursor shown over the client area (UiCursorHidden hides it). The
* shape applies from the next WM_SETCURSOR, so typically immediately. */
void UiWindow_SetCursor(UiWindow* Window, U32 Cursor);

/* Current dpi of the window (96 where the OS cannot report one, 0 for a NULL
* window). */
U32 UiWindow_GetDpi(const UiWindow* Window);

/* Monitor the window is mostly on; false for a NULL window. */
Bool UiWindow_GetMonitor(const UiWindow* Window, UiMonitor* Out);

/* Raw HWND behind the window, for direct Win32 use (the module keeps owning
* it). NULL for a NULL window. */
void* UiWindow_GetHandle(const UiWindow* Window);

// Monitors

struct UiMonitor
{
        C8 Name[32]; // OS device name, e.g. "\\.\DISPLAY1"
        I32 X; // position on the virtual screen in pixels
        I32 Y;
        I32 Width; // resolution in pixels
        I32 Height;
        Bool Primary;
        U32 DpiX; // effective dpi (96 where the OS cannot report it)
        U32 DpiY;
        U32 RefreshRate; // Hz, 0 when unknown
};

/* Number of monitors attached right now (refreshes the module cache). */
U32 Ui_GetMonitorCount();

/* Fill Out with monitor Index of the cached enumeration; false when the index
* is out of range (the cache refreshes itself when still empty). */
Bool Ui_GetMonitor(I32 Index, UiMonitor* Out);

/* Keyboard and mouse (plain OS state, no initialization required). Both key
* and button queries are gated on the calling thread owning the keyboard
* focus: keys typed into other applications (the browser, the debugger) are
* ignored, so the poll must run on the thread that pumps the messages. */

// True while the virtual key is held (GetAsyncKeyState, focus gated).
Bool Ui_IsKeyDown(U32 VirtualKey);

// True while the mouse button is held (VK_LBUTTON .. VK_XBUTTON2, gated the
// same way; pressing a window of another application never reports down).
Bool Ui_IsMouseDown(U32 VirtualKey);

// Cursor position in screen coordinates; NULL arguments are skipped.
void Ui_GetMousePosition(I32* X, I32* Y);

/* Cursor position in the window's client coordinates; false for a NULL
* window (or one whose OS window is gone). */
Bool UiWindow_GetMousePosition(const UiWindow* Window, I32* X, I32* Y);

// Move the cursor to the given screen position.
void Ui_SetCursorPosition(I32 X, I32 Y);

/* Show or hide the cursor globally (ShowCursor counter forced to the state;
* per-window hiding uses UiCursorHidden). */
void Ui_SetCursorVisible(Bool Visible);

// Clipboard (ANSI CF_TEXT)

/* Replace the clipboard content with the NUL-terminated text. Returns false
* when the clipboard cannot be opened or the OS allocation fails. */
Bool Ui_SetClipboardText(STR Text);

/* Copy the clipboard text into one allocation from the caller's gp with the
* given tag ("" when the clipboard is empty; false when there is no text or
* the allocation fails). The caller owns the buffer and frees it with
* MemoryGp_Free. */
Bool Ui_GetClipboardText(MemoryGp* Gp, U32 Tag, C8** TextOut);

// Message boxes

// Button sets for Ui_ShowMessage.
enum
{
        UiMessageOK = 0,
        UiMessageOKCancel = 1,
        UiMessageYesNo = 2,
        UiMessageYesNoCancel = 3,
        UiMessageRetryCancel = 4
};

// Icons for Ui_ShowMessage, OR-ed with the button set.
enum
{
        UiMessageIconInfo = 1U << 8,
        UiMessageIconWarning = 2U << 8,
        UiMessageIconError = 3U << 8
};

// Ui_ShowMessage return values.
enum
{
        UiMessageResultOK = 1,
        UiMessageResultCancel = 2,
        UiMessageResultRetry = 4,
        UiMessageResultYes = 6,
        UiMessageResultNo = 7
};

/* Show a modal message box with the given button set and icon (0 for a NULL
* title or text). Blocks until dismissed; window events keep dispatching
* inside its nested OS loop. */
U32 Ui_ShowMessage(STR Title, STR Text, U32 Flags);
