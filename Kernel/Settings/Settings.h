#pragma once

/*
	Central Settings Module - the JSON configuration registry

	Rules
	================================================================================
	- Call Memory_Initialize() and FileSystem_Initialize() first, then
					Settings_Initialize(), from the main thread.
					Settings_Shutdown() before FileSystem_Shutdown().
	- Register every entry first (defaults in code), then Settings_Load. A load
					applies the file onto the registered entries only: entries registered
					after a load keep their defaults until the next load. Re-loadable.
	- The module is main thread only and owns the current values: getters read
					the registry, never the file. There is one flat namespace of
					Section / Name pairs; ids are handed out once per pair.
	- Load is permissive: a missing file keeps every default (true), a file
					with unknown sections, unknown names or type mismatches keeps the
					affected entries at their current values. Only a malformed file
					(false) reports a failure; values already applied stay applied.
	- The file format is JSON: one object of section objects, each section one
					object of typed entries. C-style comments and trailing commas are
					accepted.
	- Failures never crash: NULL / false / 0. The module is silent.

	Notes
	================================================================================
	- Ids are handed out in registration order starting at 1; 0 is invalid and
					every getter of an invalid id returns false / 0 / 0.0 / NULL.
	- Registering an existing Section / Name pair returns the existing id and
					keeps the first default.
	- The registry is the containers module: a growable entry array plus a
					hash map over the combined section / name key. The map hit is verified
					against the stored names (hashes can collide); the linear scan is the
					fallback for a missed or unverified hit.
	- Strings are copied and truncated at SETTINGS_MAX_STRING - 1 characters;
					Settings_GetString returns the registry buffer, valid until the next
					Set on that entry or Settings_Shutdown.
	- Values are not validated or clamped: ranges belong to the consumers
					(the zero value of every entry stays the consumer default).
	- Save writes the registry grouped by section, in registration order, with
					2-space indentation; floats are written with %.9g so they round
					trip the 32-bit value.
	- The JSON side is the vendored sheredom json.h (see ThirdParty\Json); the
					parse tree is backed by the module's gp allocator. Save serializes
					the registry directly, no parse tree.

	Build
	================================================================================
	- Part of the Kernel project (Kernel\Settings\Settings.c), built as the
					static Kernel.lib.
*/


#include "../Utils/Types.h"

// Initial capacity of the registry lookup map; the registry grows past it.
#define SETTINGS_MAX_ENTRIES 128

// Bounds of the section, name and string copies, NUL included.
#define SETTINGS_MAX_SECTION 32
#define SETTINGS_MAX_NAME 32
#define SETTINGS_MAX_STRING 64

// Largest settings file loaded; bigger files are rejected as malformed.
#define SETTINGS_MAX_FILE_BYTES (1U << 20)

// Registry value types.
enum
{
	SettingsTypeBool = 0,
	SettingsTypeInt = 1,
	SettingsTypeFloat = 2,
	SettingsTypeString = 3
};

typedef struct SettingsParams
{
	STR Name; // optional, copied into memory reports ("settings" when NULL)
} SettingsParams;

/* Create the module's internal gp allocator and the registry containers.
* Returns false when the memory or the file system module is not initialized,
* the allocator or the containers cannot be created. Calling it again while
* initialized returns true without touching the state. */
Bool Settings_Initialize(const SettingsParams* Params);

/* Destroy the registry containers and the internal allocator (ids become
* invalid). Safe to call twice. */
void Settings_Shutdown();

Bool Settings_IsInitialized();

// Registration (defaults live in code)

/* Register the named entry and return its id (0 when a section or name is
* missing, too long, or the registration allocation fails). Registering an
* existing pair returns the existing id and keeps the first default. */
U32 Settings_RegisterBool(STR Section, STR Name, Bool Default);
U32 Settings_RegisterInt(STR Section, STR Name, I32 Default);
U32 Settings_RegisterFloat(STR Section, STR Name, F32 Default);
U32 Settings_RegisterString(STR Section, STR Name, STR Default); // NULL Default -> ""

// Values (the registry, never the file)

// False / 0 / 0.0 / NULL for an unknown id.
Bool Settings_GetBool(U32 Id);
I32 Settings_GetInt(U32 Id);
F32 Settings_GetFloat(U32 Id);
STR Settings_GetString(U32 Id);

/* Store the value (unknown ids are ignored; strings are truncated at
* SETTINGS_MAX_STRING - 1 characters). Saving is explicit through
* Settings_Save. */
void Settings_SetBool(U32 Id, Bool Value);
void Settings_SetInt(U32 Id, I32 Value);
void Settings_SetFloat(U32 Id, F32 Value);
void Settings_SetString(U32 Id, STR Value); // NULL Value -> ""

// Files

/* Load the JSON file over the registry: a missing file keeps every current
* value (true, first run); a malformed file returns false with the values
* applied so far staying applied. See Rules for what a load tolerates. */
Bool Settings_Load(STR Path);

/* Write the registry to the JSON file (plain overwrite). Returns false
* before initialization, for a NULL path, on a full save buffer or an I/O
* error. */
Bool Settings_Save(STR Path);
