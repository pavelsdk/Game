/*
	IO.c - input state, the grab mode and action binds on top of the Ui
	events (see IO.h).
*/

#include "IO.h"

#include <string.h>

// Key state bits, one byte per virtual-key code (mouse buttons included).
enum
{
	IoKeyStateDown = 1,
	IoKeyStatePressed = 2,
	IoKeyStateReleased = 4
};

#define IO_MAX_ACTION_NAME 32

typedef struct IoAction
{
	C8 Name[IO_MAX_ACTION_NAME];
	U32 Key; // bound virtual-key code, 0 = unbound
} IoAction;

typedef struct IoState
{
	Bool Initialized;
	UiWindow* Window; // attached window, NULL while detached
	UiEventFn PreviousEventFn; // callback Io_AttachWindow replaced
	U8 KeyState[256];
	I32 MouseX; // last client position from a move event
	I32 MouseY;
	Bool MouseValid; // a move event arrived since the attach
	I32 DeltaX; // frame movement, see Io_GetMouseDelta
	I32 DeltaY;
	I32 WheelDelta;
	Bool Grabbed;
	U32 Characters[IO_MAX_CHARACTERS];
	U32 CharacterCount;
	IoAction Actions[IO_MAX_ACTIONS];
	U32 ActionCount;
} IoState;

static IoState GlobalIo;

static void IoClearKeys()
{
	IoState* State = &GlobalIo;
	U32 I;

	for (I = 0; I < 256; I++)
	{
		if ((State->KeyState[I] & IoKeyStateDown) != 0)
		{
			State->KeyState[I] |= IoKeyStateReleased;
		}
		State->KeyState[I] &= (U8)~IoKeyStateDown;
	}
}

static void IoMouseMoved(I32 X, I32 Y)
{
	IoState* State = &GlobalIo;

	if (State->Grabbed)
	{
		I32 Width = 0;
		I32 Height = 0;
		I32 WindowX = 0;
		I32 WindowY = 0;

		UiWindow_GetSize(State->Window, &Width, &Height);
		State->DeltaX += X - Width / 2;
		State->DeltaY += Y - Height / 2;
		UiWindow_GetPosition(State->Window, &WindowX, &WindowY);
		Ui_SetCursorPosition(WindowX + Width / 2, WindowY + Height / 2);
	}
	else
	{
		if (State->MouseValid)
		{
			State->DeltaX += X - State->MouseX;
			State->DeltaY += Y - State->MouseY;
		}
		State->MouseValid = true;
	}
	State->MouseX = X;
	State->MouseY = Y;
}

static void IoKeyDown(U32 Key)
{
	if (Key < 256 && (GlobalIo.KeyState[Key] & IoKeyStateDown) == 0)
	{
		GlobalIo.KeyState[Key] |= IoKeyStateDown | IoKeyStatePressed;
	}
}

static void IoKeyUp(U32 Key)
{
	if (Key < 256 && (GlobalIo.KeyState[Key] & IoKeyStateDown) != 0)
	{
		GlobalIo.KeyState[Key] = (U8)((GlobalIo.KeyState[Key] & ~IoKeyStateDown) | IoKeyStateReleased);
	}
}

static void IoWindowEvent(const UiEvent* Event)
{
	IoState* State = &GlobalIo;

	switch (Event->Type)
	{
	case UiEventKeyDown:
		IoKeyDown(Event->Key);
		break;
	case UiEventKeyUp:
		IoKeyUp(Event->Key);
		break;
	case UiEventMouseDown:
	case UiEventMouseDoubleClick:
		IoKeyDown(Event->Key);
		break;
	case UiEventMouseUp:
		IoKeyUp(Event->Key);
		break;
	case UiEventMouseMove:
		IoMouseMoved(Event->X, Event->Y);
		break;
	case UiEventMouseWheel:
		State->WheelDelta += Event->WheelDelta;
		break;
	case UiEventCharacter:
		if (State->CharacterCount < IO_MAX_CHARACTERS)
		{
			State->Characters[State->CharacterCount] = Event->Key;
			State->CharacterCount++;
		}
		break;
	case UiEventWindowBlur:
		IoClearKeys();
		break;
	}
	if (State->PreviousEventFn != NULL)
	{
		State->PreviousEventFn(Event);
	}
}

// Module lifetime

Bool Io_Initialize(const IoParams* Params)
{
	if (GlobalIo.Initialized)
	{
		return true;
	}
	if (!Ui_IsInitialized())
	{
		return false;
	}
	memset(&GlobalIo, 0, sizeof(GlobalIo));
	GlobalIo.Initialized = true;
	return true;
}

void Io_Shutdown()
{
	Io_DetachWindow();
	memset(&GlobalIo, 0, sizeof(GlobalIo));
}

Bool Io_IsInitialized()
{
	return GlobalIo.Initialized;
}

// Window attach

Bool Io_AttachWindow(UiWindow* Window)
{
	IoState* State = &GlobalIo;

	if (!State->Initialized || Window == NULL)
	{
		return false;
	}
	if (State->Window == Window)
	{
		return true;
	}
	if (State->Window != NULL)
	{
		Io_DetachWindow();
	}
	State->Window = Window;
	State->PreviousEventFn = UiWindow_GetEventCallback(Window);
	UiWindow_SetEventCallback(Window, IoWindowEvent);
	return true;
}

void Io_DetachWindow()
{
	IoState* State = &GlobalIo;

	if (State->Window != NULL)
	{
		if (State->Grabbed)
		{
			UiWindow_SetCursor(State->Window, UiCursorArrow);
		}
		UiWindow_SetEventCallback(State->Window, State->PreviousEventFn);
	}
	State->Window = NULL;
	State->PreviousEventFn = NULL;
	State->Grabbed = false;
	State->MouseValid = false;
	State->MouseX = 0;
	State->MouseY = 0;
	State->DeltaX = 0;
	State->DeltaY = 0;
	State->WheelDelta = 0;
	State->CharacterCount = 0;
	IoClearKeys();
}

UiWindow* Io_GetWindow()
{
	return GlobalIo.Window;
}

// Frame

void Io_NewFrame()
{
	IoState* State = &GlobalIo;
	U32 I;

	for (I = 0; I < 256; I++)
	{
		State->KeyState[I] &= (U8)~(IoKeyStatePressed | IoKeyStateReleased);
	}
	State->DeltaX = 0;
	State->DeltaY = 0;
	State->WheelDelta = 0;
	State->CharacterCount = 0;
}

// Keyboard and mouse buttons

Bool Io_IsKeyDown(U32 VirtualKey)
{
	return VirtualKey < 256 && (GlobalIo.KeyState[VirtualKey] & IoKeyStateDown) != 0;
}

Bool Io_IsMouseDown(U32 VirtualKey)
{
	return Io_IsKeyDown(VirtualKey);
}

Bool Io_IsKeyPressed(U32 VirtualKey)
{
	return VirtualKey < 256 && (GlobalIo.KeyState[VirtualKey] & IoKeyStatePressed) != 0;
}

Bool Io_IsKeyReleased(U32 VirtualKey)
{
	return VirtualKey < 256 && (GlobalIo.KeyState[VirtualKey] & IoKeyStateReleased) != 0;
}

// Mouse

void Io_GetMousePosition(I32* X, I32* Y)
{
	if (X != NULL)
	{
		*X = GlobalIo.MouseX;
	}
	if (Y != NULL)
	{
		*Y = GlobalIo.MouseY;
	}
}

void Io_GetMouseDelta(I32* X, I32* Y)
{
	if (X != NULL)
	{
		*X = GlobalIo.DeltaX;
	}
	if (Y != NULL)
	{
		*Y = GlobalIo.DeltaY;
	}
}

I32 Io_GetWheelDelta()
{
	return GlobalIo.WheelDelta;
}

void Io_SetMouseGrabbed(Bool Grabbed)
{
	IoState* State = &GlobalIo;

	if (!State->Initialized || State->Window == NULL || State->Grabbed == Grabbed)
	{
		return;
	}
	State->Grabbed = Grabbed;
	UiWindow_SetCursor(State->Window, Grabbed ? UiCursorHidden : UiCursorArrow);
	if (Grabbed)
	{
		I32 Width = 0;
		I32 Height = 0;
		I32 WindowX = 0;
		I32 WindowY = 0;

		UiWindow_GetSize(State->Window, &Width, &Height);
		UiWindow_GetPosition(State->Window, &WindowX, &WindowY);
		Ui_SetCursorPosition(WindowX + Width / 2, WindowY + Height / 2);
	}
}

Bool Io_IsMouseGrabbed()
{
	return GlobalIo.Grabbed;
}

// Text input

U32 Io_GetCharacterCount()
{
	return GlobalIo.CharacterCount;
}

U32 Io_GetCharacter(U32 Index)
{
	return Index < GlobalIo.CharacterCount ? GlobalIo.Characters[Index] : 0;
}

// Actions

U32 Io_RegisterAction(STR Name)
{
	IoState* State = &GlobalIo;
	U32 Id = Io_FindAction(Name);
	ISize Length;

	if (Id != 0)
	{
		return Id;
	}
	Length = (Name != NULL) ? (ISize)strlen(Name) : 0;
	if (Length == 0 || Length >= IO_MAX_ACTION_NAME || State->ActionCount >= IO_MAX_ACTIONS)
	{
		return 0;
	}
	memcpy(State->Actions[State->ActionCount].Name, Name, Length + 1);
	State->Actions[State->ActionCount].Key = 0;
	State->ActionCount++;
	return State->ActionCount; // index + 1, ids start at 1
}

U32 Io_FindAction(STR Name)
{
	IoState* State = &GlobalIo;
	U32 I;

	if (Name == NULL)
	{
		return 0;
	}
	for (I = 0; I < State->ActionCount; I++)
	{
		if (strcmp(State->Actions[I].Name, Name) == 0)
		{
			return I + 1;
		}
	}
	return 0;
}

void Io_BindActionKey(U32 Action, U32 VirtualKey)
{
	if (Action == 0 || Action > GlobalIo.ActionCount || VirtualKey >= 256)
	{
		return;
	}
	GlobalIo.Actions[Action - 1].Key = VirtualKey;
}

Bool Io_ActionDown(U32 Action)
{
	U32 Key;

	if (Action == 0 || Action > GlobalIo.ActionCount)
	{
		return false;
	}
	Key = GlobalIo.Actions[Action - 1].Key;
	return Key != 0 && (GlobalIo.KeyState[Key] & IoKeyStateDown) != 0;
}

Bool Io_ActionPressed(U32 Action)
{
	U32 Key;

	if (Action == 0 || Action > GlobalIo.ActionCount)
	{
		return false;
	}
	Key = GlobalIo.Actions[Action - 1].Key;
	return Key != 0 && (GlobalIo.KeyState[Key] & IoKeyStatePressed) != 0;
}

Bool Io_ActionReleased(U32 Action)
{
	U32 Key;

	if (Action == 0 || Action > GlobalIo.ActionCount)
	{
		return false;
	}
	Key = GlobalIo.Actions[Action - 1].Key;
	return Key != 0 && (GlobalIo.KeyState[Key] & IoKeyStateReleased) != 0;
}

I32 Io_ActionAxis(U32 Negative, U32 Positive)
{
	return (Io_ActionDown(Positive) ? 1 : 0) - (Io_ActionDown(Negative) ? 1 : 0);
}
