/*
	Settings.c - the typed registry and the JSON file round trip on top of
	the containers module, the file system and the vendored json.h (see
	Settings.h).
*/

#include "Settings.h"
#include "../Memory/Memory.h"
#include "../Containers/Containers.h"
#include "../Hash/Hash.h"
#include "../FileSystem/FileSystem.h"

#define JSON_IMPLEMENTATION
#include "../ThirdParty/Json/json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Save buffer characters; bounds the file the registry can produce.
#define SETTINGS_SAVE_CHARS 49152

typedef struct SettingsEntry
{
	C8 Section[SETTINGS_MAX_SECTION];
	C8 Name[SETTINGS_MAX_NAME];
	U8 Type;
	Bool ValueBool;
	I32 ValueInt;
	F32 ValueFloat;
	C8 ValueString[SETTINGS_MAX_STRING];
} SettingsEntry;

typedef struct SettingsState
{
	Bool Initialized;
	MemoryGp* Gp;
	ContainerArray* Entries; // SettingsEntry elements, in registration order
	ContainerMap* EntryLookup; // combined section / name hash -> entry id
	C8 File[SETTINGS_SAVE_CHARS]; // Save scratch, one user at a time
} SettingsState;

static SettingsState GlobalSettings;

// Registry

// The combined section / name key of the registry lookup.
static U64 SettingsKey(STR Section, STR Name)
{
	return Hash_Combine64(Hash_String64(Section), Hash_String64(Name));
}

static SettingsEntry* SettingsEntryAt(U32 Index)
{
	return (SettingsEntry*)ContainerArray_Get(GlobalSettings.Entries, Index);
}

static SettingsEntry* SettingsEntryById(U32 Id)
{
	return Id != 0 ? SettingsEntryAt(Id - 1) : NULL;
}

// The registry scan by section and name, the lookup fallback. Returns the
// entry id, 0 when the registry does not hold the pair.
static U32 SettingsScan(STR Section, STR Name)
{
	U32 I;

	for (I = 0; I < ContainerArray_GetCount(GlobalSettings.Entries); I++)
	{
		SettingsEntry* Entry = SettingsEntryAt(I);

		if (strcmp(Entry->Section, Section) == 0 && strcmp(Entry->Name, Name) == 0)
		{
			return I + 1;
		}
	}
	return 0;
}

/* The id of the section / name pair, 0 when the registry does not hold it.
* The map hit is verified against the stored names (hashes can collide); the
* scan is the fallback for a missed or unverified hit. */
static U32 SettingsFind(STR Section, STR Name)
{
	U32* Mapped = (U32*)ContainerMap_Find(GlobalSettings.EntryLookup, SettingsKey(Section, Name));

	if (Mapped != NULL)
	{
		SettingsEntry* Entry = SettingsEntryById(*Mapped);

		if (Entry != NULL && strcmp(Entry->Section, Section) == 0 && strcmp(Entry->Name, Name) == 0)
		{
			return *Mapped;
		}
	}
	return SettingsScan(Section, Name);
}

static U32 SettingsRegister(STR Section, STR Name, U32 Type)
{
	SettingsEntry Entry;
	ISize SectionLength;
	ISize NameLength;
	U32 Id;

	if (!GlobalSettings.Initialized)
	{
		return 0;
	}
	if (Section == NULL || Name == NULL || Section[0] == 0 || Name[0] == 0)
	{
		return 0;
	}
	SectionLength = (ISize)strlen(Section);
	NameLength = (ISize)strlen(Name);
	if (SectionLength >= SETTINGS_MAX_SECTION || NameLength >= SETTINGS_MAX_NAME)
	{
		return 0;
	}
	Id = SettingsFind(Section, Name);
	if (Id != 0)
	{
		return Id; // the first registration wins
	}
	memset(&Entry, 0, sizeof(Entry));
	memcpy(Entry.Section, Section, SectionLength + 1);
	memcpy(Entry.Name, Name, NameLength + 1);
	Entry.Type = (U8)Type;
	if (ContainerArray_Push(GlobalSettings.Entries, &Entry) == NULL)
	{
		return 0;
	}
	Id = ContainerArray_GetCount(GlobalSettings.Entries); // index + 1, ids start at 1
	ContainerMap_Insert(GlobalSettings.EntryLookup, SettingsKey(Section, Name), &Id); // a failed insert only slows the next find
	return Id;
}

// Bounded copy of Src into Dst (cap characters, always NUL terminated).
static void SettingsCopyString(C8* Dst, ISize Cap, STR Src)
{
	ISize Count = (ISize)strlen(Src);

	if (Count > Cap - 1)
	{
		Count = Cap - 1;
	}
	memcpy(Dst, Src, Count);
	Dst[Count] = 0;
}

static void SettingsApplyName(STR Section, STR Name, struct json_value_s* Value)
{
	SettingsEntry* Entry = SettingsEntryById(SettingsFind(Section, Name));
	struct json_number_s* Number;
	struct json_string_s* String;

	if (Entry == NULL)
	{
		return;
	}
	switch (Entry->Type)
	{
	case SettingsTypeBool:
		if (json_value_is_true(Value))
		{
			Entry->ValueBool = true;
		}
		else if (json_value_is_false(Value))
		{
			Entry->ValueBool = false;
		}
		break;
	case SettingsTypeInt:
		Number = json_value_as_number(Value);
		if (Number != NULL)
		{
			F64 Parsed = strtod(Number->number, NULL);

			if (Parsed >= 2147483647.0)
			{
				Entry->ValueInt = 2147483647;
			}
			else if (Parsed <= -2147483648.0)
			{
				Entry->ValueInt = -2147483647 - 1;
			}
			else
			{
				Entry->ValueInt = (I32)Parsed;
			}
		}
		break;
	case SettingsTypeFloat:
		Number = json_value_as_number(Value);
		if (Number != NULL)
		{
			Entry->ValueFloat = (F32)strtod(Number->number, NULL);
		}
		break;
	case SettingsTypeString:
		String = json_value_as_string(Value);
		if (String != NULL)
		{
			SettingsCopyString(Entry->ValueString, SETTINGS_MAX_STRING, String->string);
		}
		break;
	}
}

static void* SettingsAlloc(void* UserData, size_t Size)
{
	return MemoryGp_Alloc((MemoryGp*)UserData, (ISize)Size, MemoryTagEngine);
}

// Save serialization

static Bool SettingsAppend(ISize* Length, STR Text)
{
	ISize Count = (ISize)strlen(Text);

	if (*Length + Count + 1 > SETTINGS_SAVE_CHARS)
	{
		return false;
	}
	memcpy(GlobalSettings.File + *Length, Text, Count + 1);
	*Length += Count;
	return true;
}

static Bool SettingsAppendEscaped(ISize* Length, STR Text)
{
	U32 I;

	for (I = 0; Text[I] != 0; I++)
	{
		C8 Buffer[8];
		C8 Char = Text[I];

		switch (Char)
		{
		case '"':
			Buffer[0] = '\\';
			Buffer[1] = '"';
			Buffer[2] = 0;
			break;
		case '\\':
			Buffer[0] = '\\';
			Buffer[1] = '\\';
			Buffer[2] = 0;
			break;
		case '\b':
			Buffer[0] = '\\';
			Buffer[1] = 'b';
			Buffer[2] = 0;
			break;
		case '\f':
			Buffer[0] = '\\';
			Buffer[1] = 'f';
			Buffer[2] = 0;
			break;
		case '\n':
			Buffer[0] = '\\';
			Buffer[1] = 'n';
			Buffer[2] = 0;
			break;
		case '\r':
			Buffer[0] = '\\';
			Buffer[1] = 'r';
			Buffer[2] = 0;
			break;
		case '\t':
			Buffer[0] = '\\';
			Buffer[1] = 't';
			Buffer[2] = 0;
			break;
		default:
			if ((U8)Char < 0x20)
			{
				snprintf(Buffer, sizeof(Buffer), "\\u%04x", (U32)(U8)Char);
			}
			else
			{
				Buffer[0] = Char;
				Buffer[1] = 0;
			}
			break;
		}
		if (!SettingsAppend(Length, Buffer))
		{
			return false;
		}
	}
	return true;
}

static Bool SettingsAppendEntry(ISize* Length, Bool First, const SettingsEntry* Entry)
{
	C8 Line[SETTINGS_MAX_NAME + 32];
	C8 Quoted[SETTINGS_MAX_NAME + 8];

	snprintf(Quoted, sizeof(Quoted), "\"%s\": ", Entry->Name);
	switch (Entry->Type)
	{
	case SettingsTypeBool:
		snprintf(Line, sizeof(Line), "%s%s", Quoted, Entry->ValueBool ? "true" : "false");
		break;
	case SettingsTypeInt:
		snprintf(Line, sizeof(Line), "%s%d", Quoted, Entry->ValueInt);
		break;
	case SettingsTypeFloat:
		snprintf(Line, sizeof(Line), "%s%.9g", Quoted, Entry->ValueFloat);
		break;
	default:
		snprintf(Line, sizeof(Line), "%s\"", Quoted);
		break;
	}
	if (!First)
	{
		if (!SettingsAppend(Length, ","))
		{
			return false;
		}
	}
	if (!SettingsAppend(Length, "\n    ") || !SettingsAppend(Length, Line))
	{
		return false;
	}
	if (Entry->Type == SettingsTypeString)
	{
		if (!SettingsAppendEscaped(Length, Entry->ValueString) || !SettingsAppend(Length, "\""))
		{
			return false;
		}
	}
	return true;
}

// Module lifetime

Bool Settings_Initialize(const SettingsParams* Params)
{
	SettingsState* State = &GlobalSettings;
	MemoryGpParams GpParams;

	if (State->Initialized)
	{
		return true;
	}
	if (!Memory_IsInitialized() || !FileSystem_IsInitialized())
	{
		return false;
	}
	memset(&GpParams, 0, sizeof(GpParams));
	GpParams.Name = (Params != NULL && Params->Name != NULL) ? Params->Name : "settings";
	State->Gp = MemoryGp_Create(&GpParams);
	if (State->Gp == NULL)
	{
		return false;
	}
	State->Entries = ContainerArray_Create(State->Gp, sizeof(SettingsEntry), MemoryTagEngine);
	State->EntryLookup = ContainerMap_Create(State->Gp, sizeof(U32), SETTINGS_MAX_ENTRIES, MemoryTagEngine);
	if (State->Entries == NULL || State->EntryLookup == NULL)
	{
		ContainerArray_Destroy(State->Entries);
		ContainerMap_Destroy(State->EntryLookup);
		MemoryGp_Destroy(State->Gp);
		memset(State, 0, sizeof(*State));
		return false;
	}
	State->Initialized = true;
	return true;
}

void Settings_Shutdown()
{
	if (!GlobalSettings.Initialized)
	{
		return;
	}
	ContainerArray_Destroy(GlobalSettings.Entries);
	ContainerMap_Destroy(GlobalSettings.EntryLookup);
	MemoryGp_Destroy(GlobalSettings.Gp);
	memset(&GlobalSettings, 0, sizeof(GlobalSettings));
}

Bool Settings_IsInitialized()
{
	return GlobalSettings.Initialized;
}

// Registration

U32 Settings_RegisterBool(STR Section, STR Name, Bool Default)
{
	U32 Id = SettingsRegister(Section, Name, SettingsTypeBool);

	if (Id != 0 && Id == ContainerArray_GetCount(GlobalSettings.Entries)) // a new entry takes the default
	{
		SettingsEntryById(Id)->ValueBool = Default;
	}
	return Id;
}

U32 Settings_RegisterInt(STR Section, STR Name, I32 Default)
{
	U32 Id = SettingsRegister(Section, Name, SettingsTypeInt);

	if (Id != 0 && Id == ContainerArray_GetCount(GlobalSettings.Entries))
	{
		SettingsEntryById(Id)->ValueInt = Default;
	}
	return Id;
}

U32 Settings_RegisterFloat(STR Section, STR Name, F32 Default)
{
	U32 Id = SettingsRegister(Section, Name, SettingsTypeFloat);

	if (Id != 0 && Id == ContainerArray_GetCount(GlobalSettings.Entries))
	{
		SettingsEntryById(Id)->ValueFloat = Default;
	}
	return Id;
}

U32 Settings_RegisterString(STR Section, STR Name, STR Default)
{
	U32 Id = SettingsRegister(Section, Name, SettingsTypeString);

	if (Id != 0 && Id == ContainerArray_GetCount(GlobalSettings.Entries))
	{
		Settings_SetString(Id, Default != NULL ? Default : "");
	}
	return Id;
}

// Values

Bool Settings_GetBool(U32 Id)
{
	SettingsEntry* Entry = SettingsEntryById(Id);

	return Entry != NULL && Entry->Type == SettingsTypeBool ? Entry->ValueBool : false;
}

I32 Settings_GetInt(U32 Id)
{
	SettingsEntry* Entry = SettingsEntryById(Id);

	return Entry != NULL && Entry->Type == SettingsTypeInt ? Entry->ValueInt : 0;
}

F32 Settings_GetFloat(U32 Id)
{
	SettingsEntry* Entry = SettingsEntryById(Id);

	return Entry != NULL && Entry->Type == SettingsTypeFloat ? Entry->ValueFloat : 0.0f;
}

STR Settings_GetString(U32 Id)
{
	SettingsEntry* Entry = SettingsEntryById(Id);

	return Entry != NULL && Entry->Type == SettingsTypeString ? Entry->ValueString : NULL;
}

void Settings_SetBool(U32 Id, Bool Value)
{
	SettingsEntry* Entry = SettingsEntryById(Id);

	if (Entry != NULL && Entry->Type == SettingsTypeBool)
	{
		Entry->ValueBool = Value;
	}
}

void Settings_SetInt(U32 Id, I32 Value)
{
	SettingsEntry* Entry = SettingsEntryById(Id);

	if (Entry != NULL && Entry->Type == SettingsTypeInt)
	{
		Entry->ValueInt = Value;
	}
}

void Settings_SetFloat(U32 Id, F32 Value)
{
	SettingsEntry* Entry = SettingsEntryById(Id);

	if (Entry != NULL && Entry->Type == SettingsTypeFloat)
	{
		Entry->ValueFloat = Value;
	}
}

void Settings_SetString(U32 Id, STR Value)
{
	SettingsEntry* Entry = SettingsEntryById(Id);

	if (Entry != NULL && Entry->Type == SettingsTypeString)
	{
		SettingsCopyString(Entry->ValueString, SETTINGS_MAX_STRING, Value != NULL ? Value : "");
	}
}

// Files

Bool Settings_Load(STR Path)
{
	SettingsState* State = &GlobalSettings;
	ISize Size = 0;
	void* Data = NULL;
	struct json_value_s* Tree;
	struct json_object_s* Root;
	struct json_object_element_s* SectionElement;

	if (!State->Initialized || Path == NULL)
	{
		return false;
	}
	if (!FileSystem_Exists(Path))
	{
		return true; // first run: keep the registered defaults
	}
	if (!FileSystem_ReadFile(State->Gp, Path, &Size, &Data, MemoryTagEngine))
	{
		return false;
	}
	if (Size == 0)
	{
		MemoryGp_Free(State->Gp, Data); // NULL for an empty file
		return true;
	}
	if (Size > (ISize)SETTINGS_MAX_FILE_BYTES)
	{
		MemoryGp_Free(State->Gp, Data);
		return false;
	}
	Tree = json_parse_ex(Data, (size_t)Size, json_parse_flags_allow_c_style_comments | json_parse_flags_allow_trailing_comma, SettingsAlloc, State->Gp, NULL);
	MemoryGp_Free(State->Gp, Data);
	if (Tree == NULL)
	{
		return false;
	}
	Root = json_value_as_object(Tree);
	if (Root != NULL)
	{
		for (SectionElement = Root->start; SectionElement != NULL; SectionElement = SectionElement->next)
		{
			struct json_object_s* SectionObject = json_value_as_object(SectionElement->value);
			struct json_object_element_s* EntryElement;

			if (SectionObject == NULL)
			{
				continue;
			}
			for (EntryElement = SectionObject->start; EntryElement != NULL; EntryElement = EntryElement->next)
			{
				SettingsApplyName(SectionElement->name->string, EntryElement->name->string, EntryElement->value);
			}
		}
	}
	MemoryGp_Free(State->Gp, Tree);
	return true;
}

Bool Settings_Save(STR Path)
{
	SettingsState* State = &GlobalSettings;
	ISize Length = 0;
	Bool SectionOpen = false;
	U32 EntryCount = ContainerArray_GetCount(State->Entries);
	U32 I;
	U32 J;

	if (!State->Initialized || Path == NULL)
	{
		return false;
	}
	if (!SettingsAppend(&Length, "{\n"))
	{
		return false;
	}
	for (I = 0; I < EntryCount; I++)
	{
		SettingsEntry* Current = SettingsEntryAt(I);
		Bool Duplicate = false;
		Bool First = true;

		for (J = 0; J < I; J++)
		{
			if (strcmp(SettingsEntryAt(J)->Section, Current->Section) == 0)
			{
				Duplicate = true;
				break;
			}
		}
		if (Duplicate)
		{
			continue;
		}
		if (SectionOpen)
		{
			if (!SettingsAppend(&Length, "\n  },"))
			{
				return false;
			}
		}
		if (!SettingsAppend(&Length, SectionOpen ? "\n  \"" : "  \"") || !SettingsAppend(&Length, Current->Section) || !SettingsAppend(&Length, "\": {"))
		{
			return false;
		}
		SectionOpen = true;
		for (J = 0; J < EntryCount; J++)
		{
			SettingsEntry* Entry = SettingsEntryAt(J);

			if (strcmp(Entry->Section, Current->Section) != 0)
			{
				continue;
			}
			if (!SettingsAppendEntry(&Length, First, Entry))
			{
				return false;
			}
			First = false;
		}
	}
	if (SectionOpen)
	{
		if (!SettingsAppend(&Length, "\n  }"))
		{
			return false;
		}
	}
	if (!SettingsAppend(&Length, "\n}\n"))
	{
		return false;
	}
	return FileSystem_WriteFile(Path, State->File, Length);
}
