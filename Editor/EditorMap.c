/*
        EditorMap.c - the world outliner with the entity inspector, and the
        editable map document: procedural geometry, entity classes, lights,
        triggers and spawns authored through the MapBuilder and saved as
        .pmap engine maps.
*/

#include "Editor.h"
#include "EditorIcons.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

// One editable material of the document (mirrors the material panel entry).
typedef struct EditorMaterialEntry
{
        C8 Name[64];
        F32 BaseColor[3];
        F32 Roughness;
        F32 Metallic;
        F32 Alpha;
        C8 Diffuse[EDITOR_MAX_PATH];
        C8 Normal[EDITOR_MAX_PATH];
        C8 RoughnessMetallic[EDITOR_MAX_PATH];
} EditorMaterialEntry;

// One generated mesh of the document.
typedef struct EditorDocMesh
{
        C8 Name[64];
        U32 Material;
        RendererVertex* Vertices;
        U32 VertexCount;
        U32* Indices;
        U32 IndexCount;
} EditorDocMesh;

// One placed entity (plain mesh instance).
typedef struct EditorDocEntity
{
        C8 Name[64];
        U32 Mesh;
        F32 Position[3];
        F32 Yaw;
} EditorDocEntity;

// Longest property value a document field copies.
#define EDITOR_DOC_VALUE 256

// One placed entity class instance with up to eight property overrides.
#define EDITOR_DOC_PROPERTIES 8

typedef struct EditorDocClass
{
        C8 ClassName[64];
        C8 Name[64];
        F32 Position[3];
        F32 Yaw;
        C8 Keys[EDITOR_DOC_PROPERTIES][64];
        C8 Values[EDITOR_DOC_PROPERTIES][EDITOR_DOC_VALUE];
} EditorDocClass;

typedef struct EditorDocTrigger
{
        C8 Name[64];
        C8 Data[128];
        F32 Min[3];
        F32 Max[3];
} EditorDocTrigger;

typedef struct EditorDocSpawn
{
        C8 Name[64];
        F32 Position[3];
        F32 Yaw;
} EditorDocSpawn;

typedef struct EditorDocLight
{
        F32 Position[3];
        F32 Color[3];
        F32 Intensity;
        F32 Radius;
} EditorDocLight;

// The map document.
typedef struct EditorDocument
{
        C8 Name[64]; // file name, "maps\untitled.pmap" style
        EditorMaterialEntry* Materials;
        U32 MaterialCount;
        U32 MaterialCapacity;
        EditorDocMesh* Meshes;
        U32 MeshCount;
        U32 MeshCapacity;
        EditorDocEntity* Entities;
        U32 EntityCount;
        U32 EntityCapacity;
        EditorDocClass* Classes;
        U32 ClassCount;
        U32 ClassCapacity;
        EditorDocTrigger* Triggers;
        U32 TriggerCount;
        U32 TriggerCapacity;
        EditorDocSpawn* Spawns;
        U32 SpawnCount;
        U32 SpawnCapacity;
        EditorDocLight* Lights;
        U32 LightCount;
        U32 LightCapacity;
        U32 SelectedMesh;
        U32 SelectedEntity;
        U32 SelectedClass;
        U32 SelectedMaterial;
        F32 Scroll;
        Bool OpenMaterials;
        Bool OpenGeometry;
        Bool OpenEntities;
        Bool OpenLights;
        Bool OpenTriggers;
        Bool OpenSpawns;
} EditorDocument;

static EditorDocument GlobalDocument;

// The outliner of the open world.

static F32 GlobalOutlinerScroll;

void EditorMap_OutlinerPanel(EditorState* State, EditorRect Bounds)
{
        EditorUi* Ui = &State->Ui;

        EditorUi_Rect(Ui, Bounds, Ui->Theme.Panel);
        if (State->World.MapData == NULL)
        {
                EditorUi_Icon(Ui, Bounds.X + 18.0f, Bounds.Y + 16.0f, 20.0f, EDITOR_ICON_LAYERS, Ui->Theme.TextFaint);
                EditorUi_Text(Ui, Bounds.X + 46.0f, Bounds.Y + 22.0f, "no world open", Ui->Fonts.Body, Ui->Theme.TextMuted);
                return;
        }
        {
                Map* World = State->World.MapData;
                U32 EntityCount = Map_GetEntityCount(World);
                EditorRect List = Bounds;
                EditorRect Card;
                F32 ContentHeight;
                F32 Scroll;
                U32 I;
                F32 Y;

                // the inspector card claims the bottom, the list gets the rest
                if (State->World.SelectedEntity != EDITOR_NO_SELECTION && State->World.SelectedEntity < EntityCount)
                {
                        Card = EditorRectCutBottom(&List, 168.0f);
                }
                ContentHeight = (F32)EntityCount * EDITOR_UI_ROW_HEIGHT + 8.0f;
                Scroll = EditorUi_BeginScroll(Ui, List, &GlobalOutlinerScroll, ContentHeight);
                Y = List.Y + 4.0f - Scroll;
                for (I = 0; I < EntityCount; ++I)
                {
                        MapEntityInfo Info;
                        EditorRect Row;

                        if (Y > List.Y + List.Height || Y + EDITOR_UI_ROW_HEIGHT < List.Y)
                        {
                                Y += EDITOR_UI_ROW_HEIGHT;
                                continue;
                        }
                        Row.X = List.X + 2.0f;
                        Row.Y = Y;
                        Row.Width = List.Width - 4.0f - (ContentHeight > List.Height ? EDITOR_UI_SCROLL_WIDTH : 0.0f);
                        Row.Height = EDITOR_UI_ROW_HEIGHT;
                        if (Map_GetEntity(World, I, &Info))
                        {
                                if (EditorUi_Selectable(Ui, Row, Info.Name[0] != '\0' ? Info.Name : "entity", EDITOR_ICON_CUBE, 0,
                                        State->World.SelectedEntity == I))
                                {
                                        State->World.SelectedEntity = I;
                                }
                        }
                        Y += EDITOR_UI_ROW_HEIGHT;
                }
                if (EntityCount == 0)
                {
                        EditorUi_Text(Ui, List.X + 10.0f, List.Y + 10.0f, "no entities in this world", Ui->Fonts.Body, Ui->Theme.TextFaint);
                }
                EditorUi_EndScroll(Ui);

                // the inspector card of the selection
                if (State->World.SelectedEntity != EDITOR_NO_SELECTION && State->World.SelectedEntity < EntityCount)
                {
                        MapEntityInfo Info;
                        C8 Text[160];
                        U32 Property;

                        if (!Map_GetEntity(World, State->World.SelectedEntity, &Info))
                        {
                                return;
                        }

                        EditorUi_Rect(Ui, Card, Ui->Theme.PanelRaised);
                        EditorUi_HLine(Ui, Card.X, Card.Y, Card.Width, Ui->Theme.Border);
                        EditorUi_Icon(Ui, Card.X + 10.0f, Card.Y + 8.0f, 15.0f, EDITOR_ICON_INFO, Ui->Theme.Accent);
                        EditorUi_TextClipped(Ui, Card, Info.Name[0] != '\0' ? Info.Name : "entity", Ui->Fonts.Heading, Ui->Theme.Text);
                        snprintf(Text, sizeof(Text), "mesh %u - %s", Info.Mesh, Map_GetMeshName(World, Info.Mesh));
                        EditorUi_Text(Ui, Card.X + 10.0f, Card.Y + 30.0f, Text, Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                        snprintf(Text, sizeof(Text), "bounds  %.2f  %.2f  %.2f", Info.Min[0], Info.Min[1], Info.Min[2]);
                        EditorUi_Text(Ui, Card.X + 10.0f, Card.Y + 46.0f, Text, Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                        snprintf(Text, sizeof(Text), "to      %.2f  %.2f  %.2f", Info.Max[0], Info.Max[1], Info.Max[2]);
                        EditorUi_Text(Ui, Card.X + 10.0f, Card.Y + 62.0f, Text, Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                        for (Property = 0; Property < Map_GetEntityPropertyCount(World, State->World.SelectedEntity) && Property < 4; ++Property)
                        {
                                STR Key = "";
                                STR Value = "";
                                EditorRect Row = EditorRectShrink(Card, 10.0f);

                                if (Map_GetEntityProperty(World, State->World.SelectedEntity, Property, &Key, &Value))
                                {
                                        snprintf(Text, sizeof(Text), "%s: %s", Key, Value);
                                        EditorUi_TextClipped(Ui, Row, Text, Ui->Fonts.BodySmall, Ui->Theme.TextFaint);
                                }
                        }
                }
        }
}

// Document helpers

/* Append one material / mesh / ... entry (grown by doubling, malloc based). */

static void* EditorDocGrow(void** Array, U32* Count, U32* Capacity, ISize ElementSize)
{
        if (*Count >= *Capacity)
        {
                U32 NewCapacity = *Capacity ? *Capacity * 2 : 16;
                void* NewArray = realloc(*Array, (USize)NewCapacity * (USize)ElementSize);

                if (NewArray == NULL)
                {
                        return NULL;
                }
                *Array = NewArray;
                *Capacity = NewCapacity;
        }
        ++*Count;
        return (C8*)*Array + (USize)(*Count - 1) * (USize)ElementSize;
}

/* The generated geometry: one axis aligned box or one ground plane. */

static void EditorDocMakeBox(EditorDocMesh* Mesh, const F32 Center[3], const F32 Size[3])
{
        static const F32 Faces[6][6] =
        {
                { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f },
                { -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f },
                { 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f },
                { 0.0f, -1.0f, 0.0f, -1.0f, 0.0f, 0.0f },
                { 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f },
                { 0.0f, 0.0f, -1.0f, 0.0f, -1.0f, 0.0f }
        };
        U32 I;

        Mesh->VertexCount = 24;
        Mesh->IndexCount = 36;
        Mesh->Vertices = (RendererVertex*)malloc((USize)Mesh->VertexCount * sizeof(RendererVertex));
        Mesh->Indices = (U32*)malloc((USize)Mesh->IndexCount * sizeof(U32));
        if (Mesh->Vertices == NULL || Mesh->Indices == NULL)
        {
                free(Mesh->Vertices);
                free(Mesh->Indices);
                Mesh->Vertices = NULL;
                Mesh->Indices = NULL;
                Mesh->VertexCount = 0;
                Mesh->IndexCount = 0;
                return;
        }
        for (I = 0; I < 6; ++I)
        {
                const F32* Normal = Faces[I];
                const F32* Tangent = Faces[I] + 3;
                F32 Corner[4][3];
                RendererVertex* Quad = Mesh->Vertices + I * 4;
                U32 V;

                // the face rectangle from the normal and its tangent frame
                for (V = 0; V < 4; ++V)
                {
                        F32 A = (V == 0 || V == 3) ? -1.0f : 1.0f;
                        F32 B = (V < 2) ? -1.0f : 1.0f;

                        Corner[V][0] = Center[0] + (Normal[0] * 0.5f + Tangent[0] * A * 0.5f + (Normal[0] == 0.0f && Tangent[0] == 0.0f ? 1.0f : 0.0f) * B * 0.5f) * Size[0];
                        Corner[V][1] = Center[1] + (Normal[1] * 0.5f + Tangent[1] * A * 0.5f + (Normal[1] == 0.0f && Tangent[1] == 0.0f ? 1.0f : 0.0f) * B * 0.5f) * Size[1];
                        Corner[V][2] = Center[2] + (Normal[2] * 0.5f + Tangent[2] * A * 0.5f + (Normal[2] == 0.0f && Tangent[2] == 0.0f ? 1.0f : 0.0f) * B * 0.5f) * Size[2];
                }
                for (V = 0; V < 4; ++V)
                {
                        memcpy(Quad[V].Position, Corner[V], sizeof(F32) * 3);
                        memcpy(Quad[V].Normal, Normal, sizeof(F32) * 3);
                        Quad[V].Uv[0] = (V == 0 || V == 3) ? 0.0f : 1.0f;
                        Quad[V].Uv[1] = (V < 2) ? 0.0f : 1.0f;
                }
                Mesh->Indices[I * 6 + 0] = I * 4 + 0;
                Mesh->Indices[I * 6 + 1] = I * 4 + 1;
                Mesh->Indices[I * 6 + 2] = I * 4 + 2;
                Mesh->Indices[I * 6 + 3] = I * 4 + 0;
                Mesh->Indices[I * 6 + 4] = I * 4 + 2;
                Mesh->Indices[I * 6 + 5] = I * 4 + 3;
        }
}

/* Build the document into a fresh builder and write it to Path; the path
 * also lands in Status. Returns false when the save fails. */

static Bool EditorDocSave(EditorState* State, STR Path)
{
        MapBuilder* Builder = MapBuilder_Create();
        MapMaterialDefinition* Definitions;
        U32 I;
        U32 K;
        Bool Ok;

        if (Builder == NULL)
        {
                snprintf(State->Status, sizeof(State->Status), "map document: builder allocation failed");
                return false;
        }
        Definitions = (MapMaterialDefinition*)malloc((USize)(GlobalDocument.MaterialCount ? GlobalDocument.MaterialCount : 1) * sizeof(MapMaterialDefinition));
        if (Definitions == NULL)
        {
                MapBuilder_Destroy(Builder);
                snprintf(State->Status, sizeof(State->Status), "map document: out of memory");
                return false;
        }
        memset(Definitions, 0, (USize)(GlobalDocument.MaterialCount ? GlobalDocument.MaterialCount : 1) * sizeof(MapMaterialDefinition));
        for (I = 0; I < GlobalDocument.MaterialCount; ++I)
        {
                EditorMaterialEntry* Entry = &GlobalDocument.Materials[I];

                Definitions[I].Name = Entry->Name;
                Definitions[I].BaseColor[0] = Entry->BaseColor[0];
                Definitions[I].BaseColor[1] = Entry->BaseColor[1];
                Definitions[I].BaseColor[2] = Entry->BaseColor[2];
                Definitions[I].Roughness = Entry->Roughness;
                Definitions[I].Metallic = Entry->Metallic;
                Definitions[I].Alpha = Entry->Alpha;
                Definitions[I].Diffuse = Entry->Diffuse[0] != '\0' ? Entry->Diffuse : NULL;
                Definitions[I].Normal = Entry->Normal[0] != '\0' ? Entry->Normal : NULL;
                Definitions[I].RoughnessMetallic = Entry->RoughnessMetallic[0] != '\0' ? Entry->RoughnessMetallic : NULL;
                MapBuilder_AddMaterial(Builder, &Definitions[I], NULL);
        }
        free(Definitions);
        for (I = 0; I < GlobalDocument.MeshCount; ++I)
        {
                MapMeshDefinition Mesh;

                memset(&Mesh, 0, sizeof(Mesh));
                Mesh.Name = GlobalDocument.Meshes[I].Name;
                Mesh.Material = GlobalDocument.Meshes[I].Material;
                Mesh.Vertices = GlobalDocument.Meshes[I].Vertices;
                Mesh.VertexCount = GlobalDocument.Meshes[I].VertexCount;
                Mesh.Indices = GlobalDocument.Meshes[I].Indices;
                Mesh.IndexCount = GlobalDocument.Meshes[I].IndexCount;
                MapBuilder_AddMesh(Builder, &Mesh, NULL);
        }
        for (I = 0; I < GlobalDocument.EntityCount; ++I)
        {
                MapEntityDefinition Entity;
                F32 Transform[16];

                memset(Transform, 0, sizeof(Transform));
                Transform[0] = cosf(GlobalDocument.Entities[I].Yaw);
                Transform[2] = -sinf(GlobalDocument.Entities[I].Yaw);
                Transform[5] = 1.0f;
                Transform[8] = sinf(GlobalDocument.Entities[I].Yaw);
                Transform[10] = cosf(GlobalDocument.Entities[I].Yaw);
                Transform[15] = 1.0f;
                Transform[12] = GlobalDocument.Entities[I].Position[0];
                Transform[13] = GlobalDocument.Entities[I].Position[1];
                Transform[14] = GlobalDocument.Entities[I].Position[2];
                memset(&Entity, 0, sizeof(Entity));
                Entity.Name = GlobalDocument.Entities[I].Name;
                Entity.Mesh = GlobalDocument.Entities[I].Mesh;
                memcpy(Entity.Transform, Transform, sizeof(Transform));
                MapBuilder_AddEntity(Builder, &Entity, NULL);
        }
        for (I = 0; I < GlobalDocument.ClassCount; ++I)
        {
                EditorDocClass* Class = &GlobalDocument.Classes[I];
                MapPropertyDefinition Properties[EDITOR_DOC_PROPERTIES];
                F32 Transform[16];
                U32 PropertyCount = 0;

                for (K = 0; K < EDITOR_DOC_PROPERTIES; ++K)
                {
                        if (Class->Keys[K][0] != '\0')
                        {
                                Properties[PropertyCount].Key = Class->Keys[K];
                                Properties[PropertyCount].Value = Class->Values[K];
                                ++PropertyCount;
                        }
                }
                memset(Transform, 0, sizeof(Transform));
                Transform[0] = cosf(Class->Yaw);
                Transform[2] = -sinf(Class->Yaw);
                Transform[5] = 1.0f;
                Transform[8] = sinf(Class->Yaw);
                Transform[10] = cosf(Class->Yaw);
                Transform[15] = 1.0f;
                Transform[12] = Class->Position[0];
                Transform[13] = Class->Position[1];
                Transform[14] = Class->Position[2];
                MapBuilder_AddClassEntity(Builder, Class->ClassName, Class->Name, Transform,
                        GlobalDocument.MeshCount ? GlobalDocument.SelectedMesh : 0, Properties, PropertyCount);
        }
        for (I = 0; I < GlobalDocument.LightCount; ++I)
        {
                RendererLight Light;

                memset(&Light, 0, sizeof(Light));
                memcpy(Light.Position, GlobalDocument.Lights[I].Position, sizeof(Light.Position));
                memcpy(Light.Color, GlobalDocument.Lights[I].Color, sizeof(Light.Color));
                Light.Intensity = GlobalDocument.Lights[I].Intensity;
                Light.Radius = GlobalDocument.Lights[I].Radius;
                MapBuilder_AddLight(Builder, &Light, NULL);
        }
        for (I = 0; I < GlobalDocument.TriggerCount; ++I)
        {
                MapTriggerDefinition Trigger;

                memset(&Trigger, 0, sizeof(Trigger));
                Trigger.Name = GlobalDocument.Triggers[I].Name;
                Trigger.Data = GlobalDocument.Triggers[I].Data;
                memcpy(Trigger.Min, GlobalDocument.Triggers[I].Min, sizeof(F32) * 3);
                memcpy(Trigger.Max, GlobalDocument.Triggers[I].Max, sizeof(F32) * 3);
                MapBuilder_AddTrigger(Builder, &Trigger, NULL);
        }
        for (I = 0; I < GlobalDocument.SpawnCount; ++I)
        {
                MapSpawnDefinition Spawn;

                memset(&Spawn, 0, sizeof(Spawn));
                Spawn.Name = GlobalDocument.Spawns[I].Name;
                memcpy(Spawn.Position, GlobalDocument.Spawns[I].Position, sizeof(F32) * 3);
                Spawn.Yaw = GlobalDocument.Spawns[I].Yaw;
                MapBuilder_AddSpawn(Builder, &Spawn, NULL);
        }
        Ok = MapBuilder_Save(Builder, Path);
        MapBuilder_Destroy(Builder);
        if (!Ok)
        {
                snprintf(State->Status, sizeof(State->Status), "map save failed: %s", Map_GetLastError());
                return false;
        }
        snprintf(State->Status, sizeof(State->Status), "saved '%s'", Path);
        return true;
}

void EditorMap_ShutdownDocument(EditorState* State)
{
        U32 I;

        (void)State;
        for (I = 0; I < GlobalDocument.MeshCount; ++I)
        {
                free(GlobalDocument.Meshes[I].Vertices);
                free(GlobalDocument.Meshes[I].Indices);
        }
        free(GlobalDocument.Materials);
        free(GlobalDocument.Meshes);
        free(GlobalDocument.Entities);
        free(GlobalDocument.Classes);
        free(GlobalDocument.Triggers);
        free(GlobalDocument.Spawns);
        free(GlobalDocument.Lights);
        memset(&GlobalDocument, 0, sizeof(GlobalDocument));
}

/* Add a default document: one dev material and one ground plane box. */

static void EditorDocNew(void)
{
        EditorMaterialEntry* Material;
        EditorDocMesh* Mesh;
        F32 Size[3];
        F32 Center[3];

        EditorMap_ShutdownDocument(NULL);
        snprintf(GlobalDocument.Name, sizeof(GlobalDocument.Name), "maps\\untitled.pmap");
        Material = (EditorMaterialEntry*)EditorDocGrow((void**)&GlobalDocument.Materials, &GlobalDocument.MaterialCount,
                &GlobalDocument.MaterialCapacity, (ISize)sizeof(EditorMaterialEntry));
        if (Material == NULL)
        {
                return;
        }
        memset(Material, 0, sizeof(*Material));
        snprintf(Material->Name, sizeof(Material->Name), "dev/gray");
        Material->BaseColor[0] = 0.55f;
        Material->BaseColor[1] = 0.56f;
        Material->BaseColor[2] = 0.58f;
        Material->Roughness = 0.85f;
        Material->Alpha = 0.5f;
        Mesh = (EditorDocMesh*)EditorDocGrow((void**)&GlobalDocument.Meshes, &GlobalDocument.MeshCount,
                &GlobalDocument.MeshCapacity, (ISize)sizeof(EditorDocMesh));
        if (Mesh == NULL)
        {
                return;
        }
        memset(Mesh, 0, sizeof(*Mesh));
        snprintf(Mesh->Name, sizeof(Mesh->Name), "ground");
        Mesh->Material = 0;
        Center[0] = 0.0f;
        Center[1] = -0.5f;
        Center[2] = 0.0f;
        Size[0] = 16.0f;
        Size[1] = 1.0f;
        Size[2] = 16.0f;
        EditorDocMakeBox(Mesh, Center, Size);
        GlobalDocument.OpenMaterials = true;
        GlobalDocument.OpenGeometry = true;
        GlobalDocument.OpenEntities = true;
        GlobalDocument.OpenLights = true;
}

// Small label helpers of the document panel.

static void EditorDocLabel(EditorUi* Ui, EditorRect* Rect, STR Label)
{
        EditorRect Row = EditorRectCutTop(Rect, 18.0f);

        EditorUi_Text(Ui, Row.X + 2.0f, Row.Y + 3.0f, Label, Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
}

static void EditorDocField(EditorUi* Ui, EditorRect* Rect, STR Label, C8* Buffer, U32 Cap)
{
        EditorRect Row = EditorRectCutTop(Rect, 22.0f);
        EditorRect LabelRect = EditorRectCutLeft(&Row, 84.0f);

        EditorUi_Text(Ui, LabelRect.X + 2.0f, LabelRect.Y + (LabelRect.Height - 11.0f) * 0.5f, Label, Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
        EditorUi_TextInput(Ui, Row, Buffer, Cap);
}

static void EditorDocFloat(EditorUi* Ui, EditorRect* Rect, STR Label, F32* Value)
{
        EditorRect Row = EditorRectCutTop(Rect, 22.0f);
        EditorRect LabelRect = EditorRectCutLeft(&Row, 84.0f);

        EditorUi_Text(Ui, LabelRect.X + 2.0f, LabelRect.Y + (LabelRect.Height - 11.0f) * 0.5f, Label, Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
        EditorUi_Slider(Ui, Row, "", Value, -32.0f, 32.0f);
}

// The document panel

void EditorMap_DocumentPanel(EditorState* State, EditorRect Bounds)
{
        EditorUi* Ui = &State->Ui;
        EditorRect Bar;
        EditorRect Content;
        F32 ContentHeight;
        F32 Scroll;

        EditorUi_Rect(Ui, Bounds, Ui->Theme.Panel);

        // the action bar: new, save (into the name field path), open in viewport
        Bar = EditorRectCutTop(&Bounds, 32.0f);
        {
                EditorRect Row = EditorRectShrink(Bar, 5.0f);
                EditorRect Button;

                Button = EditorRectCutLeft(&Row, 60.0f);
                if (EditorUi_Button(Ui, Button, "New", EDITOR_ICON_FILEADD))
                {
                        EditorDocNew();
                }
                Button = EditorRectCutLeft(&Row, 60.0f);
                if (EditorUi_Button(Ui, Button, "Save", EDITOR_ICON_SAVE))
                {
                        if (GlobalDocument.Name[0] != '\0')
                        {
                                STR Name = FileSystem_PathFileName(GlobalDocument.Name);

                                // create the folder part of the name (one level,
                                // like Win32: "maps\\level.pmap" needs "maps")
                                if (Name != NULL && Name != GlobalDocument.Name)
                                {
                                        C8 Parent[EDITOR_MAX_PATH];
                                        U32 Length = (U32)(UPointer)(USize)(Name - GlobalDocument.Name);

                                        if (Length > 1 && GlobalDocument.Name[Length - 1] == '\\')
                                        {
                                                --Length; // drop the trailing separator
                                        }
                                        if (Length > 0)
                                        {
                                                memcpy(Parent, GlobalDocument.Name, Length);
                                                Parent[Length] = '\0';
                                                FileSystem_CreateDirectory(Parent);
                                        }
                                }
                                EditorDocSave(State, GlobalDocument.Name);
                        }
                }
                Button = EditorRectCutLeft(&Row, 84.0f);
                if (EditorUi_ButtonEx(Ui, Button, "Open", EDITOR_ICON_PLAY, Ui->Theme.Primary, EDITOR_COLOR(0xFFFFFF, 0xFF)))
                {
                        if (EditorDocSave(State, GlobalDocument.Name))
                        {
                                EditorWorld_Open(State, GlobalDocument.Name);
                        }
                }
                EditorUi_TextInput(Ui, Row, GlobalDocument.Name, sizeof(GlobalDocument.Name));
        }

        Content = Bounds;
        // the worst case height of the open sections (collapsed ones cost
        // only their header)
        ContentHeight = 60.0f;
        ContentHeight += GlobalDocument.OpenMaterials ? 380.0f : 0.0f;
        ContentHeight += GlobalDocument.OpenGeometry ? 200.0f : 0.0f;
        ContentHeight += GlobalDocument.OpenEntities ? 660.0f : 0.0f;
        ContentHeight += GlobalDocument.OpenLights ? 140.0f : 0.0f;
        ContentHeight += GlobalDocument.OpenTriggers ? 130.0f : 0.0f;
        ContentHeight += GlobalDocument.OpenSpawns ? 90.0f : 0.0f;
        Scroll = EditorUi_BeginScroll(Ui, Content, &GlobalDocument.Scroll, ContentHeight);
        {
                EditorRect Rect;

                Rect.X = Content.X + 6.0f;
                Rect.Y = Content.Y - Scroll;
                Rect.Width = Content.Width - 12.0f - (ContentHeight > Content.Height ? EDITOR_UI_SCROLL_WIDTH : 0.0f);
                Rect.Height = ContentHeight;

                // Materials
                {
                        EditorRect Header = EditorRectCutTop(&Rect, 24.0f);

                        if (EditorUi_Header(Ui, Header, "Materials", EDITOR_ICON_PALETTE, &GlobalDocument.OpenMaterials))
                        {
                        }
                        if (GlobalDocument.OpenMaterials)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, 24.0f);
                                EditorRect Button;

                                Button = EditorRectCutRight(&Row, 30.0f);
                                if (EditorUi_IconButton(Ui, Button, EDITOR_ICON_PLUS, "Add material"))
                                {
                                        EditorMaterialEntry* Material = (EditorMaterialEntry*)EditorDocGrow((void**)&GlobalDocument.Materials,
                                                &GlobalDocument.MaterialCount, &GlobalDocument.MaterialCapacity, (ISize)sizeof(EditorMaterialEntry));

                                        if (Material != NULL)
                                        {
                                                memset(Material, 0, sizeof(*Material));
                                                snprintf(Material->Name, sizeof(Material->Name), "material_%u", GlobalDocument.MaterialCount - 1);
                                                Material->BaseColor[0] = 0.7f;
                                                Material->BaseColor[1] = 0.7f;
                                                Material->BaseColor[2] = 0.7f;
                                                Material->Roughness = 0.6f;
                                                Material->Alpha = 0.5f;
                                        }
                                }
                                Button = EditorRectCutRight(&Row, 30.0f);
                                if (EditorUi_IconButton(Ui, Button, EDITOR_ICON_IMPORT, "Import the materials of the open world"))
                                {
                                        U32 I;

                                        if (State->World.MapData != NULL)
                                        {
                                                for (I = 0; I < Map_GetMaterialCount(State->World.MapData); ++I)
                                                {
                                                        MapMaterialInfo Info;
                                                        EditorMaterialEntry* Material;

                                                        if (!Map_GetMaterial(State->World.MapData, I, &Info))
                                                        {
                                                                break;
                                                        }
                                                        Material = (EditorMaterialEntry*)EditorDocGrow((void**)&GlobalDocument.Materials,
                                                                &GlobalDocument.MaterialCount, &GlobalDocument.MaterialCapacity, (ISize)sizeof(EditorMaterialEntry));
                                                        if (Material == NULL)
                                                        {
                                                                break;
                                                        }
                                                        memset(Material, 0, sizeof(*Material));
                                                        snprintf(Material->Name, sizeof(Material->Name), "%s", Info.Name ? Info.Name : "");
                                                        memcpy(Material->BaseColor, Info.BaseColor, sizeof(Material->BaseColor));
                                                        Material->Roughness = Info.Roughness;
                                                        Material->Metallic = Info.Metallic;
                                                        Material->Alpha = Info.Alpha;
                                                        snprintf(Material->Diffuse, sizeof(Material->Diffuse), "%s", Info.Diffuse ? Info.Diffuse : "");
                                                        snprintf(Material->Normal, sizeof(Material->Normal), "%s", Info.Normal ? Info.Normal : "");
                                                        snprintf(Material->RoughnessMetallic, sizeof(Material->RoughnessMetallic), "%s", Info.RoughnessMetallic ? Info.RoughnessMetallic : "");
                                                }
                                                snprintf(State->Status, sizeof(State->Status), "imported %u materials from '%s'",
                                                        Map_GetMaterialCount(State->World.MapData), State->World.DisplayPath);
                                        }
                                }
                                if (GlobalDocument.MaterialCount > 0)
                                {
                                        C8 Label[96];
                                        EditorMaterialEntry* Material = &GlobalDocument.Materials[GlobalDocument.MaterialCount - 1];

                                        snprintf(Label, sizeof(Label), "%u - editing the last added", GlobalDocument.MaterialCount - 1);
                                        EditorUi_Text(Ui, Row.X + 4.0f, Row.Y + (Row.Height - 11.0f) * 0.5f, Label, Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                                        EditorDocField(Ui, &Rect, "Name", Material->Name, sizeof(Material->Name));
                                        {
                                                EditorRect ColorRect = EditorRectCutTop(&Rect, 62.0f);

                                                EditorUi_ColorEdit(Ui, ColorRect, "Color", Material->BaseColor);
                                        }
                                        EditorDocFloat(Ui, &Rect, "Roughness", &Material->Roughness);
                                        EditorDocFloat(Ui, &Rect, "Metallic", &Material->Metallic);
                                        EditorDocField(Ui, &Rect, "Diffuse", Material->Diffuse, sizeof(Material->Diffuse));
                                        EditorDocField(Ui, &Rect, "Normal", Material->Normal, sizeof(Material->Normal));
                                        EditorDocField(Ui, &Rect, "Rough/Metal", Material->RoughnessMetallic, sizeof(Material->RoughnessMetallic));
                                }
                                else
                                {
                                        EditorUi_Text(Ui, Rect.X + 4.0f, Rect.Y + 4.0f, "no materials - add one or import from the world", Ui->Fonts.BodySmall, Ui->Theme.TextFaint);
                                        Rect.Y += 20.0f;
                                }
                        }
                }

                // Geometry
                {
                        EditorRect Header = EditorRectCutTop(&Rect, 24.0f);

                        if (EditorUi_Header(Ui, Header, "Geometry", EDITOR_ICON_CUBE, &GlobalDocument.OpenGeometry))
                        {
                        }
                        if (GlobalDocument.OpenGeometry)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, 24.0f);
                                EditorRect Button;

                                Button = EditorRectCutRight(&Row, 72.0f);
                                if (EditorUi_Button(Ui, Button, "Plane", EDITOR_ICON_PLUS) && GlobalDocument.MaterialCount > 0)
                                {
                                        EditorDocMesh* Mesh = (EditorDocMesh*)EditorDocGrow((void**)&GlobalDocument.Meshes,
                                                &GlobalDocument.MeshCount, &GlobalDocument.MeshCapacity, (ISize)sizeof(EditorDocMesh));

                                        if (Mesh != NULL)
                                        {
                                                F32 Center[3];
                                                F32 Size[3];

                                                memset(Mesh, 0, sizeof(*Mesh));
                                                snprintf(Mesh->Name, sizeof(Mesh->Name), "plane_%u", GlobalDocument.MeshCount - 1);
                                                Mesh->Material = 0;
                                                Center[0] = 0.0f;
                                                Center[1] = 0.0f;
                                                Center[2] = 0.0f;
                                                Size[0] = 8.0f;
                                                Size[1] = 0.0f;
                                                Size[2] = 8.0f;
                                                EditorDocMakeBox(Mesh, Center, Size);
                                        }
                                }
                                Button = EditorRectCutRight(&Row, 52.0f);
                                if (EditorUi_Button(Ui, Button, "Box", EDITOR_ICON_PLUS) && GlobalDocument.MaterialCount > 0)
                                {
                                        EditorDocMesh* Mesh = (EditorDocMesh*)EditorDocGrow((void**)&GlobalDocument.Meshes,
                                                &GlobalDocument.MeshCount, &GlobalDocument.MeshCapacity, (ISize)sizeof(EditorDocMesh));

                                        if (Mesh != NULL)
                                        {
                                                F32 Center[3];
                                                F32 Size[3];

                                                memset(Mesh, 0, sizeof(*Mesh));
                                                snprintf(Mesh->Name, sizeof(Mesh->Name), "box_%u", GlobalDocument.MeshCount - 1);
                                                Mesh->Material = 0;
                                                Center[0] = 0.0f;
                                                Center[1] = 0.5f;
                                                Center[2] = 0.0f;
                                                Size[0] = 2.0f;
                                                Size[1] = 2.0f;
                                                Size[2] = 2.0f;
                                                EditorDocMakeBox(Mesh, Center, Size);
                                        }
                                }
                                EditorUi_Text(Ui, Row.X + 4.0f, Row.Y + (Row.Height - 11.0f) * 0.5f, "procedural shapes", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                                {
                                        U32 I;

                                        for (I = 0; I < GlobalDocument.MeshCount && I < 6; ++I)
                                        {
                                                C8 Label[96];

                                                snprintf(Label, sizeof(Label), "%s  -  material %u", GlobalDocument.Meshes[I].Name, GlobalDocument.Meshes[I].Material);
                                                if (EditorUi_Selectable(Ui, EditorRectCutTop(&Rect, 20.0f), Label, EDITOR_ICON_CUBE, 0,
                                                        GlobalDocument.SelectedMesh == I))
                                                {
                                                        GlobalDocument.SelectedMesh = I;
                                                }
                                        }
                                }
                        }
                }

                // Entities (class instances and plain mesh instances)
                {
                        EditorRect Header = EditorRectCutTop(&Rect, 24.0f);

                        if (EditorUi_Header(Ui, Header, "Entities", EDITOR_ICON_SHAPES, &GlobalDocument.OpenEntities))
                        {
                        }
                        if (GlobalDocument.OpenEntities)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, 24.0f);
                                EditorRect Button;

                                Button = EditorRectCutRight(&Row, 84.0f);
                                if (EditorUi_Button(Ui, Button, "Instance", EDITOR_ICON_PLUS) && GlobalDocument.MeshCount > 0)
                                {
                                        EditorDocEntity* Entity = (EditorDocEntity*)EditorDocGrow((void**)&GlobalDocument.Entities,
                                                &GlobalDocument.EntityCount, &GlobalDocument.EntityCapacity, (ISize)sizeof(EditorDocEntity));

                                        if (Entity != NULL)
                                        {
                                                memset(Entity, 0, sizeof(*Entity));
                                                snprintf(Entity->Name, sizeof(Entity->Name), "instance_%u", GlobalDocument.EntityCount - 1);
                                                Entity->Mesh = GlobalDocument.SelectedMesh;
                                        }
                                }
                                Button = EditorRectCutRight(&Row, 74.0f);
                                if (EditorUi_Button(Ui, Button, "Class", EDITOR_ICON_PLUS))
                                {
                                        EditorDocClass* Class = (EditorDocClass*)EditorDocGrow((void**)&GlobalDocument.Classes,
                                                &GlobalDocument.ClassCount, &GlobalDocument.ClassCapacity, (ISize)sizeof(EditorDocClass));

                                        if (Class != NULL)
                                        {
                                                memset(Class, 0, sizeof(*Class));
                                                snprintf(Class->ClassName, sizeof(Class->ClassName), "%s", MAP_ENTITY_CLASS_LIGHT_POINT);
                                                snprintf(Class->Name, sizeof(Class->Name), "light_%u", GlobalDocument.ClassCount - 1);
                                                Class->Position[1] = 3.0f;
                                        }
                                }
                                EditorUi_Text(Ui, Row.X + 4.0f, Row.Y + (Row.Height - 11.0f) * 0.5f, "mesh instances and entity classes", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                                {
                                        U32 I;

                                        for (I = 0; I < GlobalDocument.ClassCount && I < 8; ++I)
                                        {
                                                EditorDocClass* Class = &GlobalDocument.Classes[I];
                                                C8 Label[96];

                                                snprintf(Label, sizeof(Label), "%s - %s", Class->Name, Class->ClassName);
                                                if (EditorUi_Selectable(Ui, EditorRectCutTop(&Rect, 20.0f), Label, EDITOR_ICON_LIGHTBULB, 0,
                                                        GlobalDocument.SelectedClass == I))
                                                {
                                                        GlobalDocument.SelectedClass = I;
                                                }
                                        }
                                        if (GlobalDocument.SelectedClass < GlobalDocument.ClassCount)
                                        {
                                                EditorDocClass* Class = &GlobalDocument.Classes[GlobalDocument.SelectedClass];
                                                U32 K;

                                                EditorDocField(Ui, &Rect, "Class", Class->ClassName, sizeof(Class->ClassName));
                                                EditorDocField(Ui, &Rect, "Name", Class->Name, sizeof(Class->Name));
                                                EditorDocFloat(Ui, &Rect, "X", &Class->Position[0]);
                                                EditorDocFloat(Ui, &Rect, "Y", &Class->Position[1]);
                                                EditorDocFloat(Ui, &Rect, "Z", &Class->Position[2]);
                                                for (K = 0; K < 4 && K < EDITOR_DOC_PROPERTIES; ++K)
                                                {
                                                        EditorDocField(Ui, &Rect, K == 0 ? "Property" : " ", Class->Keys[K], sizeof(Class->Keys[K]));
                                                        EditorDocField(Ui, &Rect, "Value", Class->Values[K], sizeof(Class->Values[K]));
                                                }
                                        }
                                }
                        }
                }

                // Lights, triggers, spawns
                {
                        EditorRect Header = EditorRectCutTop(&Rect, 24.0f);

                        if (EditorUi_Header(Ui, Header, "Lights", EDITOR_ICON_LIGHTBULB, &GlobalDocument.OpenLights))
                        {
                        }
                        if (GlobalDocument.OpenLights)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, 24.0f);

                                if (EditorUi_Button(Ui, EditorRectCutRight(&Row, 74.0f), "Point", EDITOR_ICON_PLUS))
                                {
                                        EditorDocLight* Light = (EditorDocLight*)EditorDocGrow((void**)&GlobalDocument.Lights,
                                                &GlobalDocument.LightCount, &GlobalDocument.LightCapacity, (ISize)sizeof(EditorDocLight));

                                        if (Light != NULL)
                                        {
                                                memset(Light, 0, sizeof(*Light));
                                                Light->Position[1] = 4.0f;
                                                Light->Color[0] = 1.0f;
                                                Light->Color[1] = 0.85f;
                                                Light->Color[2] = 0.7f;
                                                Light->Intensity = 24.0f;
                                                Light->Radius = 12.0f;
                                        }
                                }
                                EditorUi_Text(Ui, Row.X + 4.0f, Row.Y + (Row.Height - 11.0f) * 0.5f, "static point lights", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                                if (GlobalDocument.LightCount > 0)
                                {
                                        EditorDocLight* Light = &GlobalDocument.Lights[GlobalDocument.LightCount - 1];

                                        EditorDocFloat(Ui, &Rect, "X", &Light->Position[0]);
                                        EditorDocFloat(Ui, &Rect, "Y", &Light->Position[1]);
                                        EditorDocFloat(Ui, &Rect, "Z", &Light->Position[2]);
                                }
                        }
                        Header = EditorRectCutTop(&Rect, 24.0f);
                        if (EditorUi_Header(Ui, Header, "Triggers", EDITOR_ICON_FLAG, &GlobalDocument.OpenTriggers))
                        {
                        }
                        if (GlobalDocument.OpenTriggers)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, 24.0f);

                                if (EditorUi_Button(Ui, EditorRectCutRight(&Row, 84.0f), "Volume", EDITOR_ICON_PLUS))
                                {
                                        EditorDocTrigger* Trigger = (EditorDocTrigger*)EditorDocGrow((void**)&GlobalDocument.Triggers,
                                                &GlobalDocument.TriggerCount, &GlobalDocument.TriggerCapacity, (ISize)sizeof(EditorDocTrigger));

                                        if (Trigger != NULL)
                                        {
                                                memset(Trigger, 0, sizeof(*Trigger));
                                                snprintf(Trigger->Name, sizeof(Trigger->Name), "trigger_%u", GlobalDocument.TriggerCount - 1);
                                                Trigger->Min[0] = -2.0f;
                                                Trigger->Min[1] = 0.0f;
                                                Trigger->Min[2] = -2.0f;
                                                Trigger->Max[0] = 2.0f;
                                                Trigger->Max[1] = 3.0f;
                                                Trigger->Max[2] = 2.0f;
                                        }
                                }
                                EditorUi_Text(Ui, Row.X + 4.0f, Row.Y + (Row.Height - 11.0f) * 0.5f, "trigger volumes", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                                if (GlobalDocument.TriggerCount > 0)
                                {
                                        EditorDocTrigger* Trigger = &GlobalDocument.Triggers[GlobalDocument.TriggerCount - 1];

                                        EditorDocField(Ui, &Rect, "Name", Trigger->Name, sizeof(Trigger->Name));
                                        EditorDocField(Ui, &Rect, "Data", Trigger->Data, sizeof(Trigger->Data));
                                }
                        }
                        Header = EditorRectCutTop(&Rect, 24.0f);
                        if (EditorUi_Header(Ui, Header, "Spawns", EDITOR_ICON_CROSSHAIR, &GlobalDocument.OpenSpawns))
                        {
                        }
                        if (GlobalDocument.OpenSpawns)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, 24.0f);

                                if (EditorUi_Button(Ui, EditorRectCutRight(&Row, 74.0f), "Spawn", EDITOR_ICON_PLUS))
                                {
                                        EditorDocSpawn* Spawn = (EditorDocSpawn*)EditorDocGrow((void**)&GlobalDocument.Spawns,
                                                &GlobalDocument.SpawnCount, &GlobalDocument.SpawnCapacity, (ISize)sizeof(EditorDocSpawn));

                                        if (Spawn != NULL)
                                        {
                                                memset(Spawn, 0, sizeof(*Spawn));
                                                snprintf(Spawn->Name, sizeof(Spawn->Name), "spawn_%u", GlobalDocument.SpawnCount - 1);
                                                Spawn->Position[1] = 1.0f;
                                        }
                                }
                                EditorUi_Text(Ui, Row.X + 4.0f, Row.Y + (Row.Height - 11.0f) * 0.5f, "named spawn points", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                        }
                }
        }
        EditorUi_EndScroll(Ui);
}
