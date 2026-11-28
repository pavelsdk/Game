/*
        MapEntities.c - the entity class registry, the JSON template loader
        and the runtime instances. Built-in classes and materials live in
        MapEntitiesBuiltIn.c.
*/

#include "../MapInternal.h"

#include <stdlib.h>
#include <ctype.h>

#include "../../ThirdParty/Json/json.h"

// Registry storage

typedef struct MapEntityPropertyData
{
        C8 Key[MAP_ENTITY_NAME];
        C8 Value[MAP_MAX_STRING];
        C8 Description[MAP_MAX_STRING];
} MapEntityPropertyData;

typedef struct MapEntityClassData
{
        C8 Name[MAP_ENTITY_NAME];
        C8 Base[MAP_ENTITY_NAME];
        C8 Description[MAP_MAX_STRING];
        C8 Source[MAP_MAX_STRING];
        MapEntityCategory Category;
        U32 Flags;
        MapEntityEditorSpec Editor;
        MapEntityPropertyData* Properties;
        U32 PropertyCount;
        U32 PropertyCapacity;
        MapEntitySpawnFn Spawn;
        MapEntityDestroyFn Destroy;
        void* UserData;
} MapEntityClassData;

typedef struct MapEntitiesState
{
        MapEntityClassData* Classes;
        U32 ClassCount;
        U32 ClassCapacity;
        U32* HashSlots; // open addressing: class index + 1, 0 = empty
        U32 HashMask; // bucket count - 1, a power of two
} MapEntitiesState;

static MapEntitiesState GlobalEntities;

// Class name hash (FNV-1a 32): the registry lookup is on the load hot path
// (once per entity with a classname), so it must not scan the classes.

static U32 MapEntitiesHashName(STR Name)
{
        U32 Hash = 2166136261u;

        while (*Name != '\0')
        {
                Hash ^= (U32)(unsigned char)*Name;
                Hash *= 16777619u;
                ++Name;
        }
        return Hash;
}

/* Rebuild the lookup table after an insert (re-registering keeps the class
* index, but rebuilding is simpler than patching and still O(C)). */

static Bool MapEntitiesRebuildHash()
{
        U32 Buckets = 64;
        U32 I;

        while (Buckets < GlobalEntities.ClassCount * 2)
        {
                Buckets *= 2;
        }
        if (Buckets != (GlobalEntities.HashMask + 1))
        {
                U32* Slots = (U32*)MemoryGp_Alloc(MapInternal_Gp(),
                        (ISize)Buckets * (ISize)sizeof(U32), MemoryTagAssets);

                if (Slots == NULL)
                {
                        return false;
                }
                MemoryGp_Free(MapInternal_Gp(), GlobalEntities.HashSlots);
                GlobalEntities.HashSlots = Slots;
                GlobalEntities.HashMask = Buckets - 1;
        }
        memset(GlobalEntities.HashSlots, 0, (USize)Buckets * sizeof(U32));
        for (I = 0; I < GlobalEntities.ClassCount; ++I)
        {
                U32 Slot = MapEntitiesHashName(GlobalEntities.Classes[I].Name) & GlobalEntities.HashMask;

                while (GlobalEntities.HashSlots[Slot] != 0)
                {
                        Slot = (Slot + 1) & GlobalEntities.HashMask;
                }
                GlobalEntities.HashSlots[Slot] = I + 1;
        }
        return true;
}

// Shared helpers

static void MapEntitiesCopyString(C8* Dst, ISize DstCap, STR Src)
{
        if (Dst == NULL || DstCap <= 0)
        {
                return;
        }
        if (Src == NULL)
        {
                Dst[0] = '\0';
                return;
        }
        snprintf(Dst, (USize)DstCap, "%s", Src);
}

static Bool MapEntitiesEqualsNoCase(STR A, STR B)
{
        while (*A != '\0' && *B != '\0')
        {
                if (tolower((unsigned char)*A) != tolower((unsigned char)*B))
                {
                        return false;
                }
                ++A;
                ++B;
        }
        return *A == '\0' && *B == '\0';
}

static ISize MapEntitiesFindProperty(const MapEntityPropertyData* Properties, U32 Count, STR Key)
{
        U32 I;

        if (Properties == NULL || Key == NULL)
        {
                return -1;
        }
        for (I = 0; I < Count; ++I)
        {
                if (strcmp(Properties[I].Key, Key) == 0)
                {
                        return (ISize)I;
                }
        }
        return -1;
}

static Bool MapEntitiesPushProperty(MapEntityPropertyData** Properties, U32* Count, U32* Capacity, STR Key, STR Value, STR Description)
{
        MapEntityPropertyData* Entry;

        if (*Count == *Capacity)
        {
                *Properties = (MapEntityPropertyData*)MapInternal_GrowArray(*Properties, Capacity, (ISize)sizeof(MapEntityPropertyData));
                if (*Properties == NULL)
                {
                        return false;
                }
        }
        Entry = &(*Properties)[*Count];
        memset(Entry, 0, sizeof(*Entry));
        MapEntitiesCopyString(Entry->Key, sizeof(Entry->Key), Key);
        MapEntitiesCopyString(Entry->Value, sizeof(Entry->Value), Value ? Value : "");
        MapEntitiesCopyString(Entry->Description, sizeof(Entry->Description), Description ? Description : "");
        ++*Count;
        return true;
}

static MapEntityClassData* MapEntitiesFindClassData(STR Name)
{
        U32 Slot;

        if (Name == NULL || GlobalEntities.HashSlots == NULL)
        {
                return NULL;
        }
        Slot = MapEntitiesHashName(Name) & GlobalEntities.HashMask;
        while (GlobalEntities.HashSlots[Slot] != 0)
        {
                MapEntityClassData* Class = &GlobalEntities.Classes[GlobalEntities.HashSlots[Slot] - 1];

                if (strcmp(Class->Name, Name) == 0)
                {
                        return Class;
                }
                Slot = (Slot + 1) & GlobalEntities.HashMask;
        }
        return NULL;
}

// Registration

Bool MapEntities_RegisterClass(const MapEntityClassTemplate* Template)
{
        MapEntityClassData* Slot;
        MapEntityClassData* Base = NULL;
        MapEntityPropertyData* Properties = NULL;
        U32 PropertyCount = 0;
        U32 PropertyCapacity = 0;
        U32 I;

        if (MapInternal_Gp() == NULL)
        {
                MapInternal_SetError("map module is not initialized");
                return false;
        }
        if (Template == NULL || Template->Name == NULL || Template->Name[0] == '\0')
        {
                MapInternal_SetError("entity class needs a name");
                return false;
        }
        if (Template->Base != NULL && Template->Base[0] != '\0')
        {
                Base = MapEntitiesFindClassData(Template->Base);
                if (Base == NULL)
                {
                        MapInternal_SetError("entity class base '%s' is not registered", Template->Base);
                        return false;
                }
                if (strcmp(Template->Name, Template->Base) == 0)
                {
                        MapInternal_SetError("entity class '%s' cannot be its own base", Template->Name);
                        return false;
                }
        }
        if (Template->Properties == NULL && Template->PropertyCount != 0)
        {
                MapInternal_SetError("entity class '%s' has a property count without properties", Template->Name);
                return false;
        }

        // merged property list: base defaults first, own entries replace by key
        if (Base)
        {
                for (I = 0; I < Base->PropertyCount; ++I)
                {
                        if (!MapEntitiesPushProperty(&Properties, &PropertyCount, &PropertyCapacity,
                                Base->Properties[I].Key, Base->Properties[I].Value, Base->Properties[I].Description))
                        {
                                MemoryGp_Free(MapInternal_Gp(), Properties);
                                MapInternal_SetError("entity class '%s' property allocation failed", Template->Name);
                                return false;
                        }
                }
        }
        for (I = 0; I < Template->PropertyCount; ++I)
        {
                const MapEntityPropertySpec* Spec = &Template->Properties[I];
                ISize Existing;

                if (Spec->Key == NULL || Spec->Key[0] == '\0')
                {
                        MemoryGp_Free(MapInternal_Gp(), Properties);
                        MapInternal_SetError("entity class '%s' has a property without a key", Template->Name);
                        return false;
                }
                Existing = MapEntitiesFindProperty(Properties, PropertyCount, Spec->Key);
                if (Existing >= 0)
                {
                        MapEntitiesCopyString(Properties[Existing].Value, sizeof(Properties[Existing].Value), Spec->Value ? Spec->Value : "");
                        MapEntitiesCopyString(Properties[Existing].Description, sizeof(Properties[Existing].Description), Spec->Description ? Spec->Description : "");
                }
                else if (!MapEntitiesPushProperty(&Properties, &PropertyCount, &PropertyCapacity, Spec->Key, Spec->Value, Spec->Description))
                {
                        MemoryGp_Free(MapInternal_Gp(), Properties);
                        MapInternal_SetError("entity class '%s' property allocation failed", Template->Name);
                        return false;
                }
        }

        Slot = MapEntitiesFindClassData(Template->Name);
        if (Slot == NULL)
        {
                if (GlobalEntities.ClassCount == GlobalEntities.ClassCapacity)
                {
                        GlobalEntities.Classes = (MapEntityClassData*)MapInternal_GrowArray(
                                GlobalEntities.Classes, &GlobalEntities.ClassCapacity, (ISize)sizeof(MapEntityClassData));
                        if (GlobalEntities.Classes == NULL)
                        {
                                MemoryGp_Free(MapInternal_Gp(), Properties);
                                MapInternal_SetError("entity class allocation failed");
                                return false;
                        }
                }
                Slot = &GlobalEntities.Classes[GlobalEntities.ClassCount];
                memset(Slot, 0, sizeof(*Slot));
                ++GlobalEntities.ClassCount;
        }
        else
        {
                MemoryGp_Free(MapInternal_Gp(), Slot->Properties);
        }

        memset(Slot, 0, sizeof(*Slot));
        MapEntitiesCopyString(Slot->Name, sizeof(Slot->Name), Template->Name);
        MapEntitiesCopyString(Slot->Base, sizeof(Slot->Base), Template->Base ? Template->Base : "");
        MapEntitiesCopyString(Slot->Description, sizeof(Slot->Description), Template->Description ? Template->Description : "");
        MapEntitiesCopyString(Slot->Source, sizeof(Slot->Source), "");
        Slot->Category = Template->Category != MapEntityCategoryNone || Base == NULL ? Template->Category : Base->Category;
        Slot->Flags = Template->Flags != 0 || Base == NULL ? Template->Flags : Base->Flags;
        Slot->Editor = Template->Editor;
        if (Base)
        {
                if (Slot->Editor.Color[0] == 0.0f && Slot->Editor.Color[1] == 0.0f && Slot->Editor.Color[2] == 0.0f)
                {
                        memcpy(Slot->Editor.Color, Base->Editor.Color, sizeof(Slot->Editor.Color));
                }
                if (Slot->Editor.Size == 0.0f)
                {
                        Slot->Editor.Size = Base->Editor.Size;
                }
        }
        Slot->Properties = Properties;
        Slot->PropertyCount = PropertyCount;
        Slot->PropertyCapacity = PropertyCapacity;
        Slot->Spawn = Template->Spawn ? Template->Spawn : (Base ? Base->Spawn : NULL);
        Slot->Destroy = Template->Destroy ? Template->Destroy : (Base ? Base->Destroy : NULL);
        Slot->UserData = Template->UserData ? Template->UserData : (Base ? Base->UserData : NULL);
        if (!MapEntitiesRebuildHash())
        {
                // the class itself is registered; only its fast lookup is gone.
                // Lookups fall back nowhere, so keep the registry consistent
                // by undoing the insert.
                if (Slot == &GlobalEntities.Classes[GlobalEntities.ClassCount - 1])
                {
                        --GlobalEntities.ClassCount; // a fresh insert, drop it again
                }
                MemoryGp_Free(MapInternal_Gp(), Slot->Properties);
                Slot->Properties = NULL;
                MapInternal_SetError("entity class lookup allocation failed");
                return false;
        }
        return true;
}

void MapEntities_ReleaseRegistry()
{
        U32 I;

        for (I = 0; I < GlobalEntities.ClassCount; ++I)
        {
                MemoryGp_Free(MapInternal_Gp(), GlobalEntities.Classes[I].Properties);
        }
        MemoryGp_Free(MapInternal_Gp(), GlobalEntities.Classes);
        MemoryGp_Free(MapInternal_Gp(), GlobalEntities.HashSlots);
        memset(&GlobalEntities, 0, sizeof(GlobalEntities));
}

// Class queries

Bool MapEntities_ClassExists(STR Name)
{
        return MapEntitiesFindClassData(Name) != NULL;
}

U32 MapEntities_GetClassCount()
{
        return GlobalEntities.ClassCount;
}

static void MapEntitiesClassInfo(const MapEntityClassData* Class, MapEntityClassInfo* Out)
{
        Out->Name = Class->Name;
        Out->Base = Class->Base;
        Out->Category = Class->Category;
        Out->Flags = Class->Flags;
        Out->Description = Class->Description;
        Out->Editor = Class->Editor;
        Out->PropertyCount = Class->PropertyCount;
        Out->Source = Class->Source;
}

Bool MapEntities_GetClass(U32 Index, MapEntityClassInfo* Out)
{
        if (Out == NULL || Index >= GlobalEntities.ClassCount)
        {
                return false;
        }
        MapEntitiesClassInfo(&GlobalEntities.Classes[Index], Out);
        return true;
}

Bool MapEntities_FindClass(STR Name, MapEntityClassInfo* Out)
{
        MapEntityClassData* Class = MapEntitiesFindClassData(Name);

        if (Class == NULL || Out == NULL)
        {
                return false;
        }
        MapEntitiesClassInfo(Class, Out);
        return true;
}

Bool MapEntities_GetClassProperty(STR ClassName, U32 Index, MapEntityPropertySpec* Out)
{
        MapEntityClassData* Class = MapEntitiesFindClassData(ClassName);

        if (Class == NULL || Out == NULL || Index >= Class->PropertyCount)
        {
                return false;
        }
        Out->Key = Class->Properties[Index].Key;
        Out->Value = Class->Properties[Index].Value;
        Out->Description = Class->Properties[Index].Description;
        return true;
}

Bool MapEntities_FindClassProperty(STR ClassName, STR Key, STR* ValueOut)
{
        MapEntityClassData* Class = MapEntitiesFindClassData(ClassName);
        ISize Index;

        if (Class == NULL || Key == NULL)
        {
                return false;
        }
        Index = MapEntitiesFindProperty(Class->Properties, Class->PropertyCount, Key);
        if (Index < 0)
        {
                return false;
        }
        if (ValueOut)
        {
                *ValueOut = Class->Properties[Index].Value;
        }
        return true;
}

Bool MapEntities_CompileProperties(STR ClassName, const MapPropertyDefinition* Overrides, U32 OverrideCount, MapPropertyDefinition* Out, U32 Cap, U32* CountOut)
{
        MapEntityClassData* Class = MapEntitiesFindClassData(ClassName);
        U32 Count = 0;
        U32 I;

        if (Class == NULL || Out == NULL || CountOut == NULL)
        {
                return false;
        }
        if (Class->PropertyCount + OverrideCount > Cap)
        {
                MapInternal_SetError("compiled properties of class '%s' do not fit the buffer", ClassName);
                return false;
        }
        for (I = 0; I < Class->PropertyCount; ++I)
        {
                Out[Count].Key = Class->Properties[I].Key;
                Out[Count].Value = Class->Properties[I].Value;
                ++Count;
        }
        for (I = 0; I < OverrideCount; ++I)
        {
                U32 J;
                Bool Found = false;

                if (Overrides[I].Key == NULL)
                {
                        continue;
                }
                for (J = 0; J < Count; ++J)
                {
                        if (strcmp(Out[J].Key, Overrides[I].Key) == 0)
                        {
                                Out[J].Value = Overrides[I].Value ? Overrides[I].Value : "";
                                Found = true;
                                break;
                        }
                }
                if (!Found)
                {
                        Out[Count].Key = Overrides[I].Key;
                        Out[Count].Value = Overrides[I].Value ? Overrides[I].Value : "";
                        ++Count;
                }
        }
        *CountOut = Count;
        return true;
}

// JSON templates

static MapEntityCategory MapEntitiesParseCategory(struct json_string_s* Text)
{
        if (Text == NULL)
        {
                return MapEntityCategoryNone;
        }
        if (strcmp(Text->string, "light") == 0)
        {
                return MapEntityCategoryLight;
        }
        if (strcmp(Text->string, "geometry") == 0)
        {
                return MapEntityCategoryGeometry;
        }
        if (strcmp(Text->string, "player") == 0)
        {
                return MapEntityCategoryPlayer;
        }
        if (strcmp(Text->string, "environment") == 0)
        {
                return MapEntityCategoryEnvironment;
        }
        if (strcmp(Text->string, "logic") == 0)
        {
                return MapEntityCategoryLogic;
        }
        return MapEntityCategoryNone;
}

static U32 MapEntitiesParseFlag(struct json_string_s* Text)
{
        if (Text == NULL)
        {
                return 0;
        }
        if (strcmp(Text->string, "point") == 0)
        {
                return MAP_ENTITY_CLASS_POINT;
        }
        if (strcmp(Text->string, "brush") == 0)
        {
                return MAP_ENTITY_CLASS_BRUSH;
        }
        if (strcmp(Text->string, "mesh") == 0)
        {
                return MAP_ENTITY_CLASS_MESH;
        }
        return 0;
}

static Bool MapEntitiesParseClassObject(struct json_object_s* Object, STR Source)
{
        struct json_object_element_s* Element;
        MapEntityClassTemplate Template;
        MapEntityPropertySpec* Specs = NULL;
        U32 SpecCount = 0;
        U32 SpecCapacity = 0;
        C8 Name[MAP_ENTITY_NAME];
        Bool Ok = false;
        Bool HaveName = false;

        memset(&Template, 0, sizeof(Template));
        Template.Category = MapEntityCategoryNone;
        for (Element = Object->start; Element != NULL; Element = Element->next)
        {
                if (strcmp(Element->name->string, "class") == 0)
                {
                        struct json_string_s* Text = json_value_as_string(Element->value);

                        if (Text == NULL)
                        {
                                MapInternal_SetError("'%s': \"class\" must be a string", Source);
                                goto Cleanup;
                        }
                        MapEntitiesCopyString(Name, sizeof(Name), Text->string);
                        Template.Name = Name;
                        HaveName = true;
                }
                else if (strcmp(Element->name->string, "base") == 0)
                {
                        struct json_string_s* Text = json_value_as_string(Element->value);

                        if (Text == NULL)
                        {
                                MapInternal_SetError("'%s': \"base\" must be a string", Source);
                                goto Cleanup;
                        }
                        Template.Base = Text->string;
                }
                else if (strcmp(Element->name->string, "category") == 0)
                {
                        Template.Category = MapEntitiesParseCategory(json_value_as_string(Element->value));
                }
                else if (strcmp(Element->name->string, "description") == 0)
                {
                        struct json_string_s* Text = json_value_as_string(Element->value);

                        Template.Description = Text ? Text->string : NULL;
                }
                else if (strcmp(Element->name->string, "flags") == 0)
                {
                        struct json_array_s* Array = json_value_as_array(Element->value);
                        struct json_array_element_s* Item;

                        if (Array == NULL)
                        {
                                MapInternal_SetError("'%s': \"flags\" must be an array", Source);
                                goto Cleanup;
                        }
                        for (Item = Array->start; Item != NULL; Item = Item->next)
                        {
                                Template.Flags |= MapEntitiesParseFlag(json_value_as_string(Item->value));
                        }
                }
                else if (strcmp(Element->name->string, "editor") == 0)
                {
                        struct json_object_s* Editor = json_value_as_object(Element->value);
                        struct json_object_element_s* Field;

                        if (Editor == NULL)
                        {
                                MapInternal_SetError("'%s': \"editor\" must be an object", Source);
                                goto Cleanup;
                        }
                        for (Field = Editor->start; Field != NULL; Field = Field->next)
                        {
                                if (strcmp(Field->name->string, "color") == 0)
                                {
                                        struct json_array_s* Array = json_value_as_array(Field->value);
                                        struct json_array_element_s* Item;
                                        U32 Channel = 0;

                                        if (Array == NULL)
                                        {
                                                MapInternal_SetError("'%s': editor \"color\" must be an array", Source);
                                                goto Cleanup;
                                        }
                                        for (Item = Array->start; Item != NULL && Channel < 3; Item = Item->next)
                                        {
                                                struct json_number_s* Number = json_value_as_number(Item->value);

                                                if (Number == NULL)
                                                {
                                                        MapInternal_SetError("'%s': editor \"color\" must hold numbers", Source);
                                                        goto Cleanup;
                                                }
                                                Template.Editor.Color[Channel++] = (F32)strtod(Number->number, NULL);
                                        }
                                }
                                else if (strcmp(Field->name->string, "size") == 0)
                                {
                                        struct json_number_s* Number = json_value_as_number(Field->value);

                                        if (Number)
                                        {
                                                Template.Editor.Size = (F32)strtod(Number->number, NULL);
                                        }
                                }
                                else if (strcmp(Field->name->string, "hidden") == 0)
                                {
                                        Template.Editor.Hidden = json_value_is_true(Field->value) != 0;
                                }
                        }
                }
                else if (strcmp(Element->name->string, "properties") == 0)
                {
                        struct json_object_s* Properties = json_value_as_object(Element->value);
                        struct json_object_element_s* Property;

                        if (Properties == NULL)
                        {
                                MapInternal_SetError("'%s': \"properties\" must be an object", Source);
                                goto Cleanup;
                        }
                        for (Property = Properties->start; Property != NULL; Property = Property->next)
                        {
                                struct json_string_s* Value = NULL;
                                struct json_string_s* Description = NULL;
                                struct json_object_s* Wrapper = json_value_as_object(Property->value);

                                if (Wrapper != NULL)
                                {
                                        struct json_object_element_s* Field;

                                        for (Field = Wrapper->start; Field != NULL; Field = Field->next)
                                        {
                                                if (strcmp(Field->name->string, "value") == 0)
                                                {
                                                        Value = json_value_as_string(Field->value);
                                                }
                                                else if (strcmp(Field->name->string, "description") == 0)
                                                {
                                                        Description = json_value_as_string(Field->value);
                                                }
                                        }
                                }
                                else
                                {
                                        Value = json_value_as_string(Property->value);
                                }
                                if (Value == NULL)
                                {
                                        MapInternal_SetError("'%s': property \"%s\" must be a string or a value object", Source, Property->name);
                                        goto Cleanup;
                                }
                                if (SpecCount == SpecCapacity)
                                {
                                        Specs = (MapEntityPropertySpec*)realloc(Specs, (USize)(SpecCapacity ? SpecCapacity * 2 : 8) * sizeof(MapEntityPropertySpec));
                                        if (Specs == NULL)
                                        {
                                                SpecCapacity = 0;
                                                MapInternal_SetError("'%s': out of memory reading properties", Source);
                                                goto Cleanup;
                                        }
                                        SpecCapacity = SpecCapacity ? SpecCapacity * 2 : 8;
                                }
                                Specs[SpecCount].Key = Property->name->string;
                                Specs[SpecCount].Value = Value->string;
                                Specs[SpecCount].Description = Description ? Description->string : NULL;
                                ++SpecCount;
                        }
                }
        }
        if (!HaveName)
        {
                MapInternal_SetError("'%s': entity template has no \"class\" field", Source);
                goto Cleanup;
        }
        Template.Properties = Specs;
        Template.PropertyCount = SpecCount;
        if (!MapEntities_RegisterClass(&Template))
        {
                goto Cleanup;
        }
        // the class stored its own copy; stamp the template origin into the slot
        {
                MapEntityClassData* Slot = MapEntitiesFindClassData(Name);

                if (Slot != NULL)
                {
                        MapEntitiesCopyString(Slot->Source, sizeof(Slot->Source), Source);
                }
        }
        Ok = true;

Cleanup:
        free(Specs);
        return Ok;
}

static Bool MapEntitiesLoadTemplateFile(STR Path, U32* CountOut)
{
        void* Data = NULL;
        ISize Size = 0;
        struct json_value_s* Root = NULL;
        struct json_parse_result_s ParseResult;

        memset(&ParseResult, 0, sizeof(ParseResult));
        if (!FileSystem_ReadFile(MapInternal_Gp(), Path, &Size, &Data, MemoryTagTemp))
        {
                MapInternal_SetError("reading entity template '%s' failed", Path);
                return false;
        }
        Root = json_parse_ex(Data, (size_t)Size, json_parse_flags_default, NULL, NULL, &ParseResult);
        MemoryGp_Free(MapInternal_Gp(), Data);
        if (Root == NULL)
        {
                MapInternal_SetError("parsing entity template '%s' failed at byte %u (error %d)",
                        Path, (U32)ParseResult.error_offset, (int)ParseResult.error);
                return false;
        }
        if (Root->type == json_type_object)
        {
                if (!MapEntitiesParseClassObject(json_value_as_object(Root), Path))
                {
                        free(Root);
                        return false;
                }
                if (CountOut)
                {
                        ++*CountOut;
                }
        }
        else if (Root->type == json_type_array)
        {
                struct json_array_s* Array = json_value_as_array(Root);
                struct json_array_element_s* Item;

                for (Item = Array->start; Item != NULL; Item = Item->next)
                {
                        if (Item->value->type != json_type_object)
                        {
                                MapInternal_SetError("'%s': every template array entry must be an object", Path);
                                goto Failure;
                        }
                        if (!MapEntitiesParseClassObject(json_value_as_object(Item->value), Path))
                        {
                                goto Failure;
                        }
                        if (CountOut)
                        {
                                ++*CountOut;
                        }
                }
        }
        else
        {
                MapInternal_SetError("'%s': the template root must be an object or an array", Path);
                goto Failure;
        }
        free(Root);
        return true;

Failure:
        free(Root);
        return false;
}

Bool MapEntities_LoadTemplates(STR Path, U32* CountOut)
{
        U32 Count = 0;

        if (MapInternal_Gp() == NULL)
        {
                MapInternal_SetError("map module is not initialized");
                return false;
        }
        if (!FileSystem_IsInitialized())
        {
                MapInternal_SetError("file system module is not initialized");
                return false;
        }
        if (Path == NULL || Path[0] == '\0')
        {
                MapInternal_SetError("invalid template path");
                return false;
        }
        if (FileSystem_IsDirectory(Path))
        {
                FileSystemIter* Iter = FileSystem_Begin(Path);
                FileSystemEntry Entry;

                if (Iter == NULL)
                {
                        MapInternal_SetError("opening template directory '%s' failed", Path);
                        return false;
                }
                while (FileSystem_Next(Iter, &Entry))
                {
                        C8 Child[MAP_MAX_STRING];
                        STR Extension;

                        if (Entry.Directory)
                        {
                                continue;
                        }
                        Extension = FileSystem_PathExtension(Entry.Name);
                        if (Extension == NULL || !MapEntitiesEqualsNoCase(Extension, "json"))
                        {
                                continue;
                        }
                        if (FileSystem_PathJoin(Child, sizeof(Child), Path, Entry.Name) == (ISize)-1)
                        {
                                continue;
                        }
                        if (!MapEntitiesLoadTemplateFile(Child, &Count))
                        {
                                FileSystem_End(Iter);
                                if (CountOut)
                                {
                                        *CountOut = Count;
                                }
                                return false;
                        }
                }
                FileSystem_End(Iter);
        }
        else
        {
                if (!MapEntitiesLoadTemplateFile(Path, &Count))
                {
                        if (CountOut)
                        {
                                *CountOut = Count;
                        }
                        return false;
                }
        }
        if (CountOut)
        {
                *CountOut = Count;
        }
        return true;
}

// Instances

/* Slot of a live instance pointer (the pointer was validated against the
* chunk bounds before), MAP_INSTANCE_NO_SLOT when it belongs to no chunk. */

static U32 MapEntitiesSlotOf(const Map* MapData, const MapEntityInstance* Instance)
{
        U32 C;

        for (C = 0; C < MapData->InstanceChunkCount; ++C)
        {
                const MapEntityInstance* Base = MapData->InstanceChunks[C].Slots;

                if (Instance >= Base && Instance < Base + MAP_INSTANCE_CHUNK)
                {
                        return (C << MAP_INSTANCE_CHUNK_SHIFT) + (U32)(Instance - Base);
                }
        }
        return MAP_INSTANCE_NO_SLOT;
}

MapEntityInstance* MapInternal_InstanceAt(const Map* MapData, U32 Slot)
{
        MapEntityInstance* Instance;

        if (MapData == NULL || MapData->InstanceChunks == NULL || Slot >= MapData->InstanceSlotCount)
        {
                return NULL;
        }
        Instance = &MapData->InstanceChunks[Slot >> MAP_INSTANCE_CHUNK_SHIFT].Slots[Slot & (MAP_INSTANCE_CHUNK - 1)];
        return Instance->Alive ? Instance : NULL;
}

/* Allocate one instance slot from the free list or a fresh chunk. */

static MapEntityInstance* MapEntitiesAcquireSlot(Map* MapData)
{
        MapEntityInstance* Instance;

        if (MapData->InstanceFreeHead != MAP_INSTANCE_NO_SLOT
                && MapData->InstanceChunks != NULL) // a zeroed map has no free slots yet
        {
                Instance = &MapData->InstanceChunks[MapData->InstanceFreeHead >> MAP_INSTANCE_CHUNK_SHIFT]
                        .Slots[MapData->InstanceFreeHead & (MAP_INSTANCE_CHUNK - 1)];
                MapData->InstanceFreeHead = Instance->NextFree;
                return Instance;
        }
        if ((MapData->InstanceSlotCount & (MAP_INSTANCE_CHUNK - 1)) == 0)
        {
                // a new chunk is needed (slot 0 of the very first one included)
                MapInstanceChunk Chunk;

                Chunk.Slots = (MapEntityInstance*)MemoryGp_Alloc(MapInternal_Gp(),
                        (ISize)MAP_INSTANCE_CHUNK * (ISize)sizeof(MapEntityInstance), MemoryTagAssets);
                if (Chunk.Slots == NULL)
                {
                        MapInternal_SetError("instance allocation failed");
                        return NULL;
                }
                memset(Chunk.Slots, 0, (ISize)MAP_INSTANCE_CHUNK * (ISize)sizeof(MapEntityInstance));
                if (MapData->InstanceChunkCount == MapData->InstanceChunkCapacity)
                {
                        MapData->InstanceChunks = (MapInstanceChunk*)MapInternal_GrowArray(MapData->InstanceChunks,
                                &MapData->InstanceChunkCapacity, (ISize)sizeof(MapInstanceChunk));
                        if (MapData->InstanceChunks == NULL)
                        {
                                MemoryGp_Free(MapInternal_Gp(), Chunk.Slots);
                                MapInternal_SetError("instance allocation failed");
                                return NULL;
                        }
                }
                MapData->InstanceChunks[MapData->InstanceChunkCount] = Chunk;
                ++MapData->InstanceChunkCount;
        }
        Instance = &MapData->InstanceChunks[MapData->InstanceSlotCount >> MAP_INSTANCE_CHUNK_SHIFT]
                .Slots[MapData->InstanceSlotCount & (MAP_INSTANCE_CHUNK - 1)];
        ++MapData->InstanceSlotCount;
        return Instance;
}

/* The class default of a key, NULL when the class does not set it. */

static STR MapEntitiesClassDefault(const MapEntityClassData* Class, STR Key)
{
        ISize Index = MapEntitiesFindProperty(Class->Properties, Class->PropertyCount, Key);

        return Index >= 0 ? Class->Properties[Index].Value : NULL;
}

static MapEntityInstance* MapEntitiesCreateInstance(Map* MapData, U32 ClassIndex, U32 EntityIndex, STR Name, const F32 Position[3], const MapPropertyDefinition* Overrides, U32 OverrideCount)
{
        MapEntityInstance* Instance = MapEntitiesAcquireSlot(MapData);
        U32 I;

        if (Instance == NULL)
        {
                return NULL;
        }
        memset(Instance, 0, sizeof(*Instance));
        Instance->Class = ClassIndex;
        Instance->Entity = EntityIndex;
        Instance->Light = MAP_ENTITY_NO_LIGHT;
        Instance->NextFree = MAP_INSTANCE_NO_SLOT;
        Instance->Alive = true; // the property setters only work on live slots
        MapEntitiesCopyString(Instance->Name, sizeof(Instance->Name), Name ? Name : "");
        Instance->Position[0] = Position ? Position[0] : 0.0f;
        Instance->Position[1] = Position ? Position[1] : 0.0f;
        Instance->Position[2] = Position ? Position[2] : 0.0f;
        // only the overrides are stored; everything else falls back to the
        // class defaults at lookup time (millions of instances, few classes)
        for (I = 0; I < OverrideCount; ++I)
        {
                if (Overrides[I].Key == NULL)
                {
                        continue;
                }
                if (!MapEntity_SetProperty(Instance, Overrides[I].Key, Overrides[I].Value))
                {
                        MemoryGp_Free(MapInternal_Gp(), Instance->Properties);
                        Instance->Properties = NULL;
                        Instance->PropertyCount = 0;
                        Instance->Alive = false; // back on the free list
                        Instance->NextFree = MapData->InstanceFreeHead;
                        MapData->InstanceFreeHead = MapEntitiesSlotOf(MapData, Instance);
                        MapInternal_SetError("instance property allocation failed");
                        return NULL;
                }
        }
        ++MapData->InstanceLiveCount;
        return Instance;
}

MapEntityInstance* Map_CreateEntity(Map* MapData, STR ClassName, STR Name, const F32 Position[3], const MapPropertyDefinition* Properties, U32 PropertyCount)
{
        MapEntityClassData* Class;
        MapEntityInstance* Instance;
        U32 ClassIndex;

        if (MapData == NULL || ClassName == NULL)
        {
                return NULL;
        }
        Class = MapEntitiesFindClassData(ClassName);
        if (Class == NULL)
        {
                MapInternal_SetError("entity class '%s' is not registered", ClassName);
                return NULL;
        }
        if (Properties == NULL && PropertyCount != 0)
        {
                return NULL;
        }
        ClassIndex = (U32)(Class - GlobalEntities.Classes);
        Instance = MapEntitiesCreateInstance(MapData, ClassIndex, MAP_ENTITY_NO_ENTITY, Name, Position, Properties, PropertyCount);
        if (Instance == NULL)
        {
                return NULL;
        }
        if (Class->Spawn)
        {
                Class->Spawn(Class->UserData, MapData, Instance);
        }
        return Instance;
}

void Map_DestroyEntity(Map* MapData, MapEntityInstance* Instance)
{
        MapEntityClassData* Class;
        U32 Slot;

        if (MapData == NULL || Instance == NULL || !Instance->Alive)
        {
                return;
        }
        Slot = MapEntitiesSlotOf(MapData, Instance);
        if (Slot == MAP_INSTANCE_NO_SLOT || Slot >= MapData->InstanceSlotCount)
        {
                return; // a foreign pointer, not one of this map
        }
        Class = &GlobalEntities.Classes[Instance->Class];
        if (Class->Destroy)
        {
                Class->Destroy(Class->UserData, MapData, Instance);
        }
        if (Instance->Light != MAP_ENTITY_NO_LIGHT)
        {
                Map_RemoveLight(MapData, Instance->Light);
        }
        MemoryGp_Free(MapInternal_Gp(), Instance->Properties);
        Instance->Properties = NULL;
        Instance->PropertyCount = 0;
        Instance->PropertyCapacity = 0;
        Instance->Alive = false;
        Instance->NextFree = MapData->InstanceFreeHead; // the slot waits for reuse
        MapData->InstanceFreeHead = Slot;
        --MapData->InstanceLiveCount;
}

void Map_DestroyEntities(Map* MapData)
{
        U32 Slot;

        if (MapData == NULL)
        {
                return;
        }
        for (Slot = 0; Slot < MapData->InstanceSlotCount; ++Slot)
        {
                MapEntityInstance* Instance = MapInternal_InstanceAt(MapData, Slot);

                if (Instance != NULL)
                {
                        Map_DestroyEntity(MapData, Instance);
                }
        }
}

U32 Map_GetInstanceCount(const Map* MapData)
{
        return MapData ? MapData->InstanceLiveCount : 0;
}

U32 Map_GetInstanceSlotCount(const Map* MapData)
{
        return MapData ? MapData->InstanceSlotCount : 0;
}

MapEntityInstance* Map_GetInstance(const Map* MapData, U32 Slot)
{
        return MapInternal_InstanceAt(MapData, Slot);
}

Bool MapEntity_GetInfo(const MapEntityInstance* Instance, MapEntityInstanceInfo* Out)
{
        MapEntityClassData* Class;

        if (Instance == NULL || !Instance->Alive || Out == NULL || Instance->Class >= GlobalEntities.ClassCount)
        {
                return false;
        }
        Class = &GlobalEntities.Classes[Instance->Class];
        Out->ClassName = Class->Name;
        Out->Name = Instance->Name;
        Out->Category = Class->Category;
        Out->Flags = Class->Flags;
        memcpy(Out->Position, Instance->Position, sizeof(Out->Position));
        Out->PropertyCount = Class->PropertyCount + Instance->PropertyCount;
        Out->Entity = Instance->Entity;
        return true;
}

/* The instance that owns one dynamic light (swap-remove fixup). */
static MapEntityInstance* MapEntitiesInstanceByLight(Map* MapData, U32 DynamicIndex)
{
        U32 Slot;

        for (Slot = 0; Slot < MapData->InstanceSlotCount; ++Slot)
        {
                MapEntityInstance* Instance = MapInternal_InstanceAt(MapData, Slot);

                if (Instance != NULL && Instance->Light == DynamicIndex)
                {
                        return Instance;
                }
        }
        return NULL;
}

U32 MapEntity_GetPropertyCount(const MapEntityInstance* Instance)
{
        if (Instance == NULL || !Instance->Alive || Instance->Class >= GlobalEntities.ClassCount)
        {
                return 0;
        }
        // class defaults plus the overrides the class does not know
        {
                const MapEntityClassData* Class = &GlobalEntities.Classes[Instance->Class];
                U32 Extra = 0;
                U32 I;

                for (I = 0; I < Instance->PropertyCount; ++I)
                {
                        if (MapEntitiesFindProperty(Class->Properties, Class->PropertyCount, Instance->Properties[I].Key) < 0)
                        {
                                ++Extra;
                        }
                }
                return Class->PropertyCount + Extra;
        }
}

Bool MapEntity_GetProperty(const MapEntityInstance* Instance, U32 Index, STR* Key, STR* Value)
{
        const MapEntityClassData* Class;
        U32 I;

        if (Instance == NULL || !Instance->Alive || Instance->Class >= GlobalEntities.ClassCount)
        {
                return false;
        }
        Class = &GlobalEntities.Classes[Instance->Class];
        if (Index < Class->PropertyCount)
        {
                // a class default, with the instance override applied when set
                STR ClassKey = Class->Properties[Index].Key;
                STR Override = NULL;

                MapEntity_FindProperty(Instance, ClassKey, &Override);
                if (Key)
                {
                        *Key = ClassKey;
                }
                if (Value)
                {
                        *Value = Override ? Override : Class->Properties[Index].Value;
                }
                return true;
        }
        // then the overrides the class does not know, in override order
        Index -= Class->PropertyCount;
        for (I = 0; I < Instance->PropertyCount; ++I)
        {
                if (MapEntitiesFindProperty(Class->Properties, Class->PropertyCount, Instance->Properties[I].Key) >= 0)
                {
                        continue;
                }
                if (Index == 0)
                {
                        if (Key)
                        {
                                *Key = Instance->Properties[I].Key;
                        }
                        if (Value)
                        {
                                *Value = Instance->Properties[I].Value;
                        }
                        return true;
                }
                --Index;
        }
        return false;
}

Bool MapEntity_FindProperty(const MapEntityInstance* Instance, STR Key, STR* Value)
{
        U32 I;

        if (Instance == NULL || Key == NULL || !Instance->Alive)
        {
                return false;
        }
        // the instance override wins, the class default answers the rest
        for (I = 0; I < Instance->PropertyCount; ++I)
        {
                if (strcmp(Instance->Properties[I].Key, Key) == 0)
                {
                        if (Value)
                        {
                                *Value = Instance->Properties[I].Value;
                        }
                        return true;
                }
        }
        if (Instance->Class < GlobalEntities.ClassCount)
        {
                const MapEntityClassData* Class = &GlobalEntities.Classes[Instance->Class];
                STR Default = MapEntitiesClassDefault(Class, Key);

                if (Default != NULL)
                {
                        if (Value)
                        {
                                *Value = Default;
                        }
                        return true;
                }
        }
        return false;
}

Bool MapEntity_SetProperty(MapEntityInstance* Instance, STR Key, STR Value)
{
        const MapEntityClassData* Class;
        STR Default;
        U32 I;

        if (Instance == NULL || !Instance->Alive || Key == NULL || Key[0] == '\0')
        {
                return false;
        }
        Class = (Instance->Class < GlobalEntities.ClassCount) ? &GlobalEntities.Classes[Instance->Class] : NULL;
        Default = Class ? MapEntitiesClassDefault(Class, Key) : NULL;
        for (I = 0; I < Instance->PropertyCount; ++I)
        {
                if (strcmp(Instance->Properties[I].Key, Key) == 0)
                {
                        if (Default != NULL && strcmp(Value ? Value : "", Default) == 0)
                        {
                                // back at the class default: drop the override
                                for (; I + 1 < Instance->PropertyCount; ++I)
                                {
                                        Instance->Properties[I] = Instance->Properties[I + 1];
                                }
                                --Instance->PropertyCount;
                                return true;
                        }
                        MapEntitiesCopyString(Instance->Properties[I].Value, sizeof(Instance->Properties[0].Value), Value ? Value : "");
                        return true;
                }
        }
        if (Default != NULL && strcmp(Value ? Value : "", Default) == 0)
        {
                return true; // the class default already answers this key
        }
        if (Instance->PropertyCount == Instance->PropertyCapacity)
        {
                Instance->Properties = (MapInstanceProperty*)MapInternal_GrowArray(Instance->Properties,
                        &Instance->PropertyCapacity, (ISize)sizeof(MapInstanceProperty));
                if (Instance->Properties == NULL)
                {
                        return false;
                }
        }
        MapEntitiesCopyString(Instance->Properties[Instance->PropertyCount].Key, sizeof(Instance->Properties[0].Key), Key);
        MapEntitiesCopyString(Instance->Properties[Instance->PropertyCount].Value, sizeof(Instance->Properties[0].Value), Value ? Value : "");
        ++Instance->PropertyCount;
        return true;
}

// Dynamic lights

U32 Map_AddLight(Map* MapData, const RendererLight* Light)
{
        U32 Index;

        if (MapData == NULL || Light == NULL)
        {
                return MAP_ENTITY_NO_LIGHT;
        }
        if (!isfinite(Light->Position[0]) || !isfinite(Light->Position[1]) || !isfinite(Light->Position[2])
                || !isfinite(Light->Color[0]) || !isfinite(Light->Color[1]) || !isfinite(Light->Color[2])
                || !isfinite(Light->Intensity) || !isfinite(Light->Radius))
        {
                return MAP_ENTITY_NO_LIGHT;
        }
        if (MapData->DynamicLightCount == MapData->DynamicLightCapacity)
        {
                MapData->DynamicLights = (RendererLight*)MapInternal_GrowArray(MapData->DynamicLights,
                        &MapData->DynamicLightCapacity, (ISize)sizeof(RendererLight));
                if (MapData->DynamicLights == NULL)
                {
                        return MAP_ENTITY_NO_LIGHT;
                }
        }
        Index = MapData->DynamicLightCount;
        MapData->DynamicLights[Index] = *Light;
        ++MapData->DynamicLightCount;
        return Index;
}

Bool Map_RemoveLight(Map* MapData, U32 DynamicIndex)
{
        MapEntityInstance* Owner;
        MapEntityInstance* LastOwner;
        U32 Last;

        if (MapData == NULL || DynamicIndex >= MapData->DynamicLightCount)
        {
                return false;
        }
        Last = MapData->DynamicLightCount - 1;
        Owner = MapEntitiesInstanceByLight(MapData, DynamicIndex);
        if (Owner != NULL)
        {
                Owner->Light = MAP_ENTITY_NO_LIGHT;
        }
        if (DynamicIndex != Last)
        {
                LastOwner = MapEntitiesInstanceByLight(MapData, Last);
                MapData->DynamicLights[DynamicIndex] = MapData->DynamicLights[Last];
                if (LastOwner != NULL)
                {
                        LastOwner->Light = DynamicIndex;
                }
        }
        --MapData->DynamicLightCount;
        return true;
}

U32 Map_GetStaticLightCount(const Map* MapData)
{
        return MapData ? MapData->LightCount : 0;
}

U32 Map_CollectLights(const Map* MapData, RendererLight* Out, U32 Cap)
{
        U32 Count = 0;
        U32 I;

        if (MapData == NULL)
        {
                return 0;
        }
        for (I = 0; I < MapData->LightCount && Count < Cap; ++I)
        {
                if (Out)
                {
                        Out[Count] = MapData->Lights[I];
                }
                ++Count;
        }
        for (I = 0; I < MapData->DynamicLightCount && Count < Cap; ++I)
        {
                if (Out)
                {
                        Out[Count] = MapData->DynamicLights[I];
                }
                ++Count;
        }
        return Count; // the copied count: callers feed it straight into RendererOutput_BeginFrame
}

// Load pass: group ids and classname instances (main thread, after the upload)

void MapEntities_Attach(Map* MapData)
{
        U32 I;

        if (MapData == NULL)
        {
                return;
        }

        // render groups: the "group" property of map entities
        for (I = 0; I < MapData->EntityCount; ++I)
        {
                STR Group = NULL;

                if (Map_FindEntityProperty(MapData, I, MAP_KEY_GROUP, &Group) && Group != NULL && Group[0] != '\0')
                {
                        MapData->Entities[I].GroupId = MapInternal_InternGroup(MapData, Group);
                }
        }

        // instances: entities with a known "classname"
        for (I = 0; I < MapData->EntityCount; ++I)
        {
                STR ClassName = NULL;
                MapEntityClassData* Class;
                MapPropertyDefinition* Overrides = NULL;
                U32 OverrideCount = 0;
                MapEntityInstance* Instance;
                const MapEntityData* Entity = &MapData->Entities[I];
                U32 P;

                if (!Map_FindEntityProperty(MapData, I, MAP_KEY_CLASSNAME, &ClassName) || ClassName == NULL || ClassName[0] == '\0')
                {
                        continue;
                }
                Class = MapEntitiesFindClassData(ClassName);
                if (Class == NULL)
                {
                        continue; // plain map data, the game interprets it
                }
                if (Entity->PropertyCount)
                {
                        Overrides = (MapPropertyDefinition*)MemoryGp_Alloc(MapInternal_Gp(),
                                (ISize)Entity->PropertyCount * (ISize)sizeof(MapPropertyDefinition), MemoryTagTemp);
                        if (Overrides == NULL)
                        {
                                continue;
                        }
                        for (P = 0; P < Entity->PropertyCount; ++P)
                        {
                                Map_GetEntityProperty(MapData, I, P, &Overrides[P].Key, &Overrides[P].Value);
                        }
                        OverrideCount = Entity->PropertyCount;
                }
                Instance = MapEntitiesCreateInstance(MapData, (U32)(Class - GlobalEntities.Classes), I,
                        MapInternal_GetString(MapData, Entity->Name), &Entity->Transform[12], Overrides, OverrideCount);
                MemoryGp_Free(MapInternal_Gp(), Overrides);
                if (Instance == NULL)
                {
                        continue;
                }
                if (Class->Spawn)
                {
                        Class->Spawn(Class->UserData, MapData, Instance);
                }
        }
}

// Teardown (before the map tables go away; Destroy callbacks still see a live map)

void MapEntities_Detach(Map* MapData)
{
        U32 C;

        if (MapData == NULL)
        {
                return;
        }
        Map_DestroyEntities(MapData);
        for (C = 0; C < MapData->InstanceChunkCount; ++C)
        {
                MemoryGp_Free(MapInternal_Gp(), MapData->InstanceChunks[C].Slots);
        }
        MemoryGp_Free(MapInternal_Gp(), MapData->InstanceChunks);
        MapData->InstanceChunks = NULL;
        MapData->InstanceChunkCount = 0;
        MapData->InstanceChunkCapacity = 0;
        MapData->InstanceSlotCount = 0;
        MapData->InstanceFreeHead = MAP_INSTANCE_NO_SLOT;
        MapData->InstanceLiveCount = 0;
        MemoryGp_Free(MapInternal_Gp(), MapData->Groups);
        MapData->Groups = NULL;
        MapData->GroupCount = 0;
        MapData->GroupCapacity = 0;
        MemoryGp_Free(MapInternal_Gp(), MapData->DynamicLights);
        MapData->DynamicLights = NULL;
        MapData->DynamicLightCount = 0;
        MapData->DynamicLightCapacity = 0;
}

// Light compilation (built-in light classes and the editor share it)

Bool MapEntities_CompileLight(STR ClassName, const MapPropertyDefinition* Overrides, U32 OverrideCount, const F32 Position[3], RendererLight* Out)
{
        MapEntityClassData* Class;
        MapPropertyDefinition* Merged = NULL;
        U32 MergedCount = 0;
        U32 Capacity;
        U32 I;
        Bool Ok = false;

        Class = MapEntitiesFindClassData(ClassName);
        if (Class == NULL || Out == NULL)
        {
                return false;
        }
        if (Class->Category != MapEntityCategoryLight)
        {
                MapInternal_SetError("entity class '%s' is not a light", ClassName);
                return false;
        }
        Capacity = Class->PropertyCount + OverrideCount + 1;
        Merged = (MapPropertyDefinition*)MemoryGp_Alloc(MapInternal_Gp(),
                (ISize)Capacity * (ISize)sizeof(MapPropertyDefinition), MemoryTagTemp);
        if (Merged == NULL)
        {
                return false;
        }
        if (!MapEntities_CompileProperties(ClassName, Overrides, OverrideCount, Merged, Capacity, &MergedCount))
        {
                goto Cleanup;
        }
        memset(Out, 0, sizeof(*Out));
        Out->Color[0] = 1.0f;
        Out->Color[1] = 1.0f;
        Out->Color[2] = 1.0f;
        Out->Intensity = 1.0f;
        Out->Radius = 10.0f;
        if (Position != NULL)
        {
                memcpy(Out->Position, Position, sizeof(Out->Position));
        }
        for (I = 0; I < MergedCount; ++I)
        {
                if (strcmp(Merged[I].Key, MAP_KEY_COLOR) == 0 && Merged[I].Value != NULL)
                {
                        MapInternal_ParseVector3(Merged[I].Value, Out->Color);
                }
                else if (strcmp(Merged[I].Key, MAP_KEY_INTENSITY) == 0 && Merged[I].Value != NULL)
                {
                        Out->Intensity = (F32)strtod(Merged[I].Value, NULL);
                }
                else if (strcmp(Merged[I].Key, MAP_KEY_RADIUS) == 0 && Merged[I].Value != NULL)
                {
                        Out->Radius = (F32)strtod(Merged[I].Value, NULL);
                }
        }
        if (Out->Radius <= 0.0f)
        {
                Out->Radius = 10.0f;
        }
        Ok = true;

Cleanup:
        MemoryGp_Free(MapInternal_Gp(), Merged);
        return Ok;
}
