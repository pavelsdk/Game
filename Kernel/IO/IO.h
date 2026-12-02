#pragma once

/*
	Central IO Module - player input and device control on top of the Ui events

	Rules
	================================================================================
	- Call Memory_Initialize() and Ui_Initialize() first, then Io_Initialize(),
			from the main thread. Io_Shutdown() before Ui_Shutdown().
	- Attach the game window with Io_AttachWindow before the first frame. The
			module chains itself in front of the window's event callback: every event
			still reaches the previous callback, input events additionally feed the
			state below. Detaching restores the previous callback.
	- One frame is Io_NewFrame() (clears the per-frame state), Ui_PollEvents()
			(events accumulate), then the queries. The queries stay valid until the
			next Io_NewFrame.
	- The whole module is main thread only (input rides the Ui message pump).
			Without an attached window every query reports the released state.
	- Keys are Win32 virtual-key codes; mouse buttons are VK_LBUTTON ..
			VK_XBUTTON2 in the same code space. Window blur clears every held key
			and button (reporting their releases) so nothing stays held through a
			lost focus.
	- Actions translate keys into named semantics; the binds are the code
			defaults, a later settings pass can rebind them through the ids.
	- Failures never crash: NULL / false / 0. The module is silent.

	Notes
	================================================================================
	- Key and button queries are event state, not OS polling: keys held when the
			window is unfocused do not register. A key pressed and released between
			two Io_NewFrame calls still reports a full press-and-release pair.
	- The grab mode is the mouse look primitive: while grabbed the cursor is
			hidden and recentered on every move, and Io_GetMouseDelta reports the
			movement relative to the window center (screen edges never stop the
			camera). Ungrabbed, the delta is the plain cursor movement of the frame.
			Grabbing recenters immediately, so the first frame after grabbing
			carries no jump.
	- Wheel deltas are raw OS deltas (multiples of WHEEL_DELTA, usually 120),
			summed over the frame.
	- Characters are the UiEventCharacter UTF-32 codepoints of the frame, in
			order, valid until the next Io_NewFrame.
	- Actions live in the containers module: a growable array plus a hash map
			over the action name. The map hit is verified against the stored name
			(hashes can collide) with the linear scan as the fallback.
	- The device output side is the cursor control of the grab mode; gamepad
			rumble and friends land in this module later.

	Build
	================================================================================
	- Part of the Kernel project (Kernel\IO\IO.c), built as the static Kernel.lib.
*/


#include "../UI/UI.h"

// Characters kept per frame; more are dropped.
#define IO_MAX_CHARACTERS 64

typedef struct IoParams
{
	STR Name; // optional, copied into memory reports ("io" when NULL)
} IoParams;

/* Create the module's gp allocator and the action containers. Returns false
* when the memory or the ui module is not initialized, or the allocator or the
* containers cannot be created. Calling it again while initialized returns
* true without touching the state. */
Bool Io_Initialize(const IoParams* Params);

/* Detach the window (restoring its previous event callback), destroy the
* action containers and the internal allocator, and reset the module state.
* Safe to call twice. */
void Io_Shutdown();

Bool Io_IsInitialized();

/* Chain the module in front of the window's event callback. Returns false
* before initialization or for a NULL window; true when already attached. */
Bool Io_AttachWindow(UiWindow* Window);

/* Restore the window's previous event callback and reset the input state. */
void Io_DetachWindow();

// The attached window, NULL when detached.
UiWindow* Io_GetWindow();

/* Start one input frame: clears the press / release edges, the mouse and wheel
* deltas and the character buffer. Call before Ui_PollEvents. */
void Io_NewFrame();

// Keyboard and mouse buttons (virtual-key codes)

// True while the key is held.
Bool Io_IsKeyDown(U32 VirtualKey);

// True while the mouse button is held (VK_LBUTTON .. VK_XBUTTON2).
Bool Io_IsMouseDown(U32 VirtualKey);

// True when the key went down this frame.
Bool Io_IsKeyPressed(U32 VirtualKey);

// True when the key came up this frame.
Bool Io_IsKeyReleased(U32 VirtualKey);

// Mouse

// Cursor position in the attached window's client coordinates; NULL
// arguments are skipped.
void Io_GetMousePosition(I32* X, I32* Y);

/* Movement of the frame: grabbed, relative to the window center (see the
* grab mode); ungrabbed, the plain cursor movement. NULL arguments are
* skipped. */
void Io_GetMouseDelta(I32* X, I32* Y);

// Summed raw wheel delta of the frame (positive scrolls away).
I32 Io_GetWheelDelta();

/* Enter or leave the grab mode: the cursor is hidden and recentered while
* grabbed, shown again when released. */
void Io_SetMouseGrabbed(Bool Grabbed);

Bool Io_IsMouseGrabbed();

// Text input

// Number of characters of the frame.
U32 Io_GetCharacterCount();

// The Index'th UTF-32 character of the frame, 0 when out of range.
U32 Io_GetCharacter(U32 Index);

// Actions

/* Register the named action and return its id (0 when the name is missing,
* empty, too long, or the registration allocation fails). Registering the
* same name again returns the same id without touching its bind. */
U32 Io_RegisterAction(STR Name);

// The id of the named action, 0 when unknown.
U32 Io_FindAction(STR Name);

/* Bind the action to the key (a virtual-key code; mouse buttons are keys
* here). The bind replaces the previous one; 0 unbinds. Unknown ids and key
* codes >= 256 are ignored. */
void Io_BindActionKey(U32 Action, U32 VirtualKey);

// True while the action's key is held; unbound or unknown actions are up.
Bool Io_ActionDown(U32 Action);

// True when the action's key went down this frame.
Bool Io_ActionPressed(U32 Action);

// True when the action's key came up this frame.
Bool Io_ActionReleased(U32 Action);

/* -1 while the negative action is held, +1 while the positive one is, 0
* otherwise (both held cancel out). */
I32 Io_ActionAxis(U32 Negative, U32 Positive);
