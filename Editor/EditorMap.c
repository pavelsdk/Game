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
        U32 Mesh; // the geometry the class is placed on (light and spawn classes ignore it)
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
        C8 Name[EDITOR_MAX_PATH]; // save path, relative to the working directory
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
        U32 SelectedLight;
        U32 SelectedTrigger;
        U32 SelectedSpawn;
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
                if (Bounds.Width > 60.0f && Bounds.Height > 40.0f)
                {
                        EditorUi_Text(Ui, Bounds.X + 46.0f, Bounds.Y + 24.0f, "no world open", Ui->Fonts.Body, Ui->Theme.TextMuted);
                }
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
                        Card = EditorRectCutBottom(&List, 150.0f);
                        if (List.Height < 40.0f)
                        {
                                List.Height = 40.0f; // keep the last rows clickable above the card
                        }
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
                                EditorUi_PushId(Ui, I); // rows keep their identity while the list scrolls
                                if (EditorUi_Selectable(Ui, Row, Info.Name[0] != '\0' ? Info.Name : "entity", EDITOR_ICON_CUBE, 0, State->World.SelectedEntity == I))
                                {
                                        State->World.SelectedEntity = I;
                                }
                                EditorUi_PopId(Ui);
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
                        {
                                // the title clears the info icon, the bounds keep the card edge
                                EditorRect Title = Card;

                                Title.X += 32.0f;
                                Title.Width -= 32.0f;
                                EditorUi_TextClipped(Ui, Title, Info.Name[0] != '\0' ? Info.Name : "entity", Ui->Fonts.Heading, Ui->Theme.Text);
                        }
                        {
                                STR MeshName = Map_GetMeshName(World, Info.Mesh);

                                snprintf(Text, sizeof(Text), "mesh %u - %s", Info.Mesh, MeshName ? MeshName : "?");
                        }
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

                                Row.Height = 14.0f;

                                Row.Y += 78.0f + 14.0f * (F32)Property; // one line per property, below the bounds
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

/* The generated geometry: one axis aligned box. Every face is a rectangle
 * from its normal and a tangent frame picked so that Tangent x Bitangent =
 * Normal: the four corners then wind counter-clockwise seen from outside,
 * which is what the renderer's back-face culling keeps. */

static void EditorDocMakeBox(EditorDocMesh* Mesh, const F32 Center[3], const F32 Size[3])
{
        static const F32 Faces[6][6] =
        {
                { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f },
                { -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f },
                { 0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 0.0f },
                { 0.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f },
                { 0.0f, 0.0f, 1.0f, 0.0f, -1.0f, 0.0f },
                { 0.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f }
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

/* One horizontal ground plane: a single quad facing up, not a squashed box. */

static void EditorDocMakePlane(EditorDocMesh* Mesh, const F32 Center[3], const F32 Size[3])
{
        static const F32 Normal[3] = { 0.0f, 1.0f, 0.0f };
        static const F32 Tangent[3] = { -1.0f, 0.0f, 0.0f }; // Tangent x Bitangent = Normal, like the box faces
        static const F32 Bitangent[3] = { 0.0f, 0.0f, 1.0f };

        Mesh->VertexCount = 4;
        Mesh->IndexCount = 6;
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
        {
                U32 V;

                for (V = 0; V < 4; ++V)
                {
                        F32 A = (V == 0 || V == 3) ? -1.0f : 1.0f;
                        F32 B = (V < 2) ? -1.0f : 1.0f;

                        Mesh->Vertices[V].Position[0] = Center[0] + (Tangent[0] * A + Bitangent[0] * B) * 0.5f * Size[0];
                        Mesh->Vertices[V].Position[1] = Center[1];
                        Mesh->Vertices[V].Position[2] = Center[2] + (Tangent[2] * A + Bitangent[2] * B) * 0.5f * Size[2];
                        memcpy(Mesh->Vertices[V].Normal, Normal, sizeof(F32) * 3);
                        Mesh->Vertices[V].Uv[0] = (V == 0 || V == 3) ? 0.0f : 1.0f;
                        Mesh->Vertices[V].Uv[1] = (V < 2) ? 0.0f : 1.0f;
                }
        }
        Mesh->Indices[0] = 0;
        Mesh->Indices[1] = 1;
        Mesh->Indices[2] = 2;
        Mesh->Indices[3] = 0;
        Mesh->Indices[4] = 2;
        Mesh->Indices[5] = 3;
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
        Ok = true;
        for (I = 0; I < GlobalDocument.MaterialCount && Ok; ++I)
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
                if (!MapBuilder_AddMaterial(Builder, &Definitions[I], NULL))
                {
                        snprintf(State->Status, sizeof(State->Status), "map document: material %u could not be added", I);
                        Ok = false;
                }
        }
        free(Definitions);
        for (I = 0; I < GlobalDocument.MeshCount && Ok; ++I)
        {
                MapMeshDefinition Mesh;

                memset(&Mesh, 0, sizeof(Mesh));
                Mesh.Name = GlobalDocument.Meshes[I].Name;
                Mesh.Material = GlobalDocument.Meshes[I].Material;
                Mesh.Vertices = GlobalDocument.Meshes[I].Vertices;
                Mesh.VertexCount = GlobalDocument.Meshes[I].VertexCount;
                Mesh.Indices = GlobalDocument.Meshes[I].Indices;
                Mesh.IndexCount = GlobalDocument.Meshes[I].IndexCount;
                if (!MapBuilder_AddMesh(Builder, &Mesh, NULL))
                {
                        snprintf(State->Status, sizeof(State->Status), "map document: mesh %u could not be added", I);
                        Ok = false;
                }
        }
        for (I = 0; I < GlobalDocument.EntityCount && Ok; ++I)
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
                if (!MapBuilder_AddEntity(Builder, &Entity, NULL))
                {
                        snprintf(State->Status, sizeof(State->Status), "map document: entity %u could not be added", I);
                        Ok = false;
                }
        }
        for (I = 0; I < GlobalDocument.ClassCount && Ok; ++I)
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
                // the class owns its mesh: the one picked when it was placed,
                // not whatever the geometry list selects while saving
                if (!MapBuilder_AddClassEntity(Builder, Class->ClassName, Class->Name, Transform, Class->Mesh < GlobalDocument.MeshCount ? Class->Mesh : 0, Properties, PropertyCount))
                {
                        snprintf(State->Status, sizeof(State->Status), "map document: class entity %u could not be added", I);
                        Ok = false;
                }
        }
        for (I = 0; I < GlobalDocument.LightCount && Ok; ++I)
        {
                RendererLight Light;

                memset(&Light, 0, sizeof(Light));
                memcpy(Light.Position, GlobalDocument.Lights[I].Position, sizeof(Light.Position));
                memcpy(Light.Color, GlobalDocument.Lights[I].Color, sizeof(Light.Color));
                Light.Intensity = GlobalDocument.Lights[I].Intensity;
                Light.Radius = GlobalDocument.Lights[I].Radius;
                if (!MapBuilder_AddLight(Builder, &Light, NULL))
                {
                        snprintf(State->Status, sizeof(State->Status), "map document: light %u could not be added", I);
                        Ok = false;
                }
        }
        for (I = 0; I < GlobalDocument.TriggerCount && Ok; ++I)
        {
                MapTriggerDefinition Trigger;

                memset(&Trigger, 0, sizeof(Trigger));
                Trigger.Name = GlobalDocument.Triggers[I].Name;
                Trigger.Data = GlobalDocument.Triggers[I].Data;
                memcpy(Trigger.Min, GlobalDocument.Triggers[I].Min, sizeof(F32) * 3);
                memcpy(Trigger.Max, GlobalDocument.Triggers[I].Max, sizeof(F32) * 3);
                if (!MapBuilder_AddTrigger(Builder, &Trigger, NULL))
                {
                        snprintf(State->Status, sizeof(State->Status), "map document: trigger %u could not be added", I);
                        Ok = false;
                }
        }
        for (I = 0; I < GlobalDocument.SpawnCount && Ok; ++I)
        {
                MapSpawnDefinition Spawn;

                memset(&Spawn, 0, sizeof(Spawn));
                Spawn.Name = GlobalDocument.Spawns[I].Name;
                memcpy(Spawn.Position, GlobalDocument.Spawns[I].Position, sizeof(Spawn.Position));
                Spawn.Yaw = GlobalDocument.Spawns[I].Yaw;
                if (!MapBuilder_AddSpawn(Builder, &Spawn, NULL))
                {
                        snprintf(State->Status, sizeof(State->Status), "map document: spawn %u could not be added", I);
                        Ok = false;
                }
        }
        if (!Ok)
        {
                MapBuilder_Destroy(Builder);
                return false;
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

/* Add a default document: one dev material and one ground plane. */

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
        Mesh = (EditorDocMesh*)EditorDocGrow((void**)&GlobalDocument.Meshes, &GlobalDocument.MeshCount, &GlobalDocument.MeshCapacity, (ISize)sizeof(EditorDocMesh));
        if (Mesh == NULL)
        {
                return;
        }
        memset(Mesh, 0, sizeof(*Mesh));
        snprintf(Mesh->Name, sizeof(Mesh->Name), "ground");
        Mesh->Material = 0;
        Center[0] = 0.0f;
        Center[1] = 0.0f;
        Center[2] = 0.0f;
        Size[0] = 16.0f;
        Size[1] = 0.0f;
        Size[2] = 16.0f;
        EditorDocMakePlane(Mesh, Center, Size);
        GlobalDocument.SelectedMesh = 0;
        GlobalDocument.SelectedEntity = 0;
        GlobalDocument.SelectedClass = 0;
        GlobalDocument.SelectedMaterial = 0;
        GlobalDocument.Scroll = 0.0f;
        GlobalDocument.OpenMaterials = true;
        GlobalDocument.OpenGeometry = true;
        GlobalDocument.OpenEntities = true;
        GlobalDocument.OpenLights = true;
}

// Small label helpers of the document panel.

static void EditorDocField(EditorUi* Ui, EditorRect* Rect, STR Label, C8* Buffer, U32 Cap)
{
        EditorRect Row = EditorRectCutTop(Rect, 22.0f);
        EditorRect LabelRect = EditorRectCutLeft(&Row, 84.0f);

        EditorUi_Text(Ui, LabelRect.X + 2.0f, EditorUi_TextY(LabelRect, Ui->Fonts.BodySmall), Label, Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
        EditorUi_TextInput(Ui, Row, Buffer, Cap);
}

static void EditorDocFloat(EditorUi* Ui, EditorRect* Rect, STR Label, F32* Value, F32 Min, F32 Max)
{
        EditorRect Row = EditorRectCutTop(Rect, 22.0f);
        EditorRect LabelRect = EditorRectCutLeft(&Row, 84.0f);

        EditorUi_Text(Ui, LabelRect.X + 2.0f, EditorUi_TextY(LabelRect, Ui->Fonts.BodySmall), Label, Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
        EditorUi_Slider(Ui, Row, "", Value, Min, Max);
}

// The document panel

/* Section heights of the document scroll. Every value matches one drawn
 * widget row exactly, so the scrollbar covers the whole content; the header
 * of a section counts even while collapsed, because it is always drawn. */
#define EDITOR_DOC_HEADER 24.0f
#define EDITOR_DOC_ROW 20.0f
#define EDITOR_DOC_BAR 32.0f
#define EDITOR_DOC_FIELD 22.0f

void EditorMap_DocumentPanel(EditorState* State, EditorRect Bounds)
{
        EditorUi* Ui = &State->Ui;
        EditorRect Bar;
        EditorRect Content;
        F32 ContentHeight;
        F32 Scroll;

        EditorUi_Rect(Ui, Bounds, Ui->Theme.Panel);

        // the action bar: new (with a confirmation), save into the name field
        // path, open the saved document in the viewport
        Bar = EditorRectCutTop(&Bounds, 32.0f);
        {
                EditorRect Row = EditorRectShrink(Bar, 5.0f);
                EditorRect Button;

                Button = EditorRectCutLeft(&Row, 60.0f);
                if (EditorUi_Button(Ui, Button, "New", EDITOR_ICON_FILEADD))
                {
                        if (Ui_ShowMessage("Phosphor Editor", "Start a new map document? Unsaved changes are lost.", UiMessageYesNo | UiMessageIconWarning) == UiMessageResultYes)
                        {
                                EditorDocNew();
                        }
                }
                Button = EditorRectCutLeft(&Row, 60.0f);
                if (EditorUi_Button(Ui, Button, "Save", EDITOR_ICON_SAVE))
                {
                        if (GlobalDocument.Name[0] != '\0')
                        {
                                STR Name = FileSystem_PathFileName(GlobalDocument.Name);

                                // create every missing level of the folder part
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
                                                U32 Sep;

                                                memcpy(Parent, GlobalDocument.Name, Length);
                                                Parent[Length] = '\0';
                                                for (Sep = 0; Sep < Length; ++Sep)
                                                {
                                                        if (Parent[Sep] == '\\' && Sep > 0)
                                                        {
                                                                C8 Cut = Parent[Sep];

                                                                Parent[Sep] = '\0';
                                                                FileSystem_CreateDirectory(Parent);
                                                                Parent[Sep] = Cut;
                                                        }
                                                }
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
        // the heights follow the real widget rows of each section
        ContentHeight = EDITOR_DOC_BAR;
        ContentHeight += EDITOR_DOC_HEADER;
        if (GlobalDocument.OpenMaterials)
        {
                ContentHeight += EDITOR_DOC_HEADER;
                if (GlobalDocument.MaterialCount > 0)
                {
                        ContentHeight += EDITOR_DOC_ROW * (F32)GlobalDocument.MaterialCount;
                        ContentHeight += EDITOR_DOC_FIELD + 62.0f + 2.0f * EDITOR_DOC_FIELD + 3.0f * EDITOR_DOC_FIELD + 8.0f;
                }
                else
                {
                        ContentHeight += EDITOR_DOC_ROW;
                }
        }
        ContentHeight += EDITOR_DOC_HEADER;
        if (GlobalDocument.OpenGeometry)
        {
                ContentHeight += EDITOR_DOC_HEADER + EDITOR_DOC_ROW * (F32)GlobalDocument.MeshCount + 4.0f;
        }
        ContentHeight += EDITOR_DOC_HEADER;
        if (GlobalDocument.OpenEntities)
        {
                ContentHeight += EDITOR_DOC_HEADER
                        + EDITOR_DOC_ROW * (F32)GlobalDocument.EntityCount
                        + EDITOR_DOC_ROW * (F32)GlobalDocument.ClassCount;
                if (GlobalDocument.SelectedEntity < GlobalDocument.EntityCount)
                {
                        ContentHeight += 6.0f * EDITOR_DOC_FIELD + 4.0f;
                }
                if (GlobalDocument.SelectedClass < GlobalDocument.ClassCount)
                {
                        ContentHeight += 3.0f * EDITOR_DOC_FIELD + 3.0f * EDITOR_DOC_FIELD
                                + (F32)EDITOR_DOC_PROPERTIES * 2.0f * EDITOR_DOC_FIELD + 8.0f;
                }
        }
        ContentHeight += EDITOR_DOC_HEADER;
        if (GlobalDocument.OpenLights)
        {
                ContentHeight += EDITOR_DOC_HEADER + EDITOR_DOC_ROW * (F32)GlobalDocument.LightCount;
                if (GlobalDocument.SelectedLight < GlobalDocument.LightCount)
                {
                        ContentHeight += 8.0f * EDITOR_DOC_FIELD + 4.0f;
                }
        }
        ContentHeight += EDITOR_DOC_HEADER;
        if (GlobalDocument.OpenTriggers)
        {
                ContentHeight += EDITOR_DOC_HEADER + EDITOR_DOC_ROW * (F32)GlobalDocument.TriggerCount;
                if (GlobalDocument.SelectedTrigger < GlobalDocument.TriggerCount)
                {
                        ContentHeight += 2.0f * EDITOR_DOC_FIELD + 6.0f * EDITOR_DOC_FIELD + 4.0f;
                }
        }
        ContentHeight += EDITOR_DOC_HEADER;
        if (GlobalDocument.OpenSpawns)
        {
                ContentHeight += EDITOR_DOC_HEADER + EDITOR_DOC_ROW * (F32)GlobalDocument.SpawnCount;
                if (GlobalDocument.SelectedSpawn < GlobalDocument.SpawnCount)
                {
                        ContentHeight += 5.0f * EDITOR_DOC_FIELD + 4.0f;
                }
        }
        Scroll = EditorUi_BeginScroll(Ui, Content, &GlobalDocument.Scroll, ContentHeight);
        {
                EditorRect Rect;

                Rect.X = Content.X + 6.0f;
                Rect.Y = Content.Y - Scroll;
                Rect.Width = Content.Width - 12.0f - (ContentHeight > Content.Height ? EDITOR_UI_SCROLL_WIDTH : 0.0f);
                Rect.Height = ContentHeight;

                // Materials
                {
                        EditorRect Header = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);

                        if (EditorUi_Header(Ui, Header, "Materials", EDITOR_ICON_PALETTE, &GlobalDocument.OpenMaterials))
                        {
                        }
                        if (GlobalDocument.OpenMaterials)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);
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
                                                GlobalDocument.SelectedMaterial = GlobalDocument.MaterialCount - 1;
                                        }
                                }
                                Button = EditorRectCutRight(&Row, 30.0f);
                                if (EditorUi_IconButton(Ui, Button, EDITOR_ICON_IMPORT, "Replace with the materials of the open world"))
                                {
                                        U32 I;

                                        // a replace, not an append: clicking twice must not duplicate the table
                                        if (State->World.MapData != NULL)
                                        {
                                                GlobalDocument.MaterialCount = 0;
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
                                                if (GlobalDocument.SelectedMaterial >= GlobalDocument.MaterialCount)
                                                {
                                                        GlobalDocument.SelectedMaterial = GlobalDocument.MaterialCount ? GlobalDocument.MaterialCount - 1 : 0;
                                                }
                                                snprintf(State->Status, sizeof(State->Status), "imported %u materials from '%s'", Map_GetMaterialCount(State->World.MapData), State->World.DisplayPath);
                                        }
                                }
                                EditorUi_Text(Ui, Row.X + 4.0f, EditorUi_TextY(Row, Ui->Fonts.BodySmall), "the materials of the document", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                                if (GlobalDocument.MaterialCount > 0)
                                {
                                        U32 I;

                                        for (I = 0; I < GlobalDocument.MaterialCount; ++I)
                                        {
                                                C8 Label[96];

                                                snprintf(Label, sizeof(Label), "%u - %s", I, GlobalDocument.Materials[I].Name);
                                                EditorUi_PushId(Ui, 0x4A17 + I);
                                                if (EditorUi_Selectable(Ui, EditorRectCutTop(&Rect, EDITOR_DOC_ROW), Label, EDITOR_ICON_TEXTURE,
                                                        EditorUi_SwatchColor(GlobalDocument.Materials[I].BaseColor), GlobalDocument.SelectedMaterial == I))
                                                {
                                                        GlobalDocument.SelectedMaterial = I;
                                                }
                                                EditorUi_PopId(Ui);
                                        }
                                        if (GlobalDocument.SelectedMaterial >= GlobalDocument.MaterialCount)
                                        {
                                                GlobalDocument.SelectedMaterial = GlobalDocument.MaterialCount - 1;
                                        }
                                        {
                                                EditorMaterialEntry* Material = &GlobalDocument.Materials[GlobalDocument.SelectedMaterial];

                                                EditorDocField(Ui, &Rect, "Name", Material->Name, sizeof(Material->Name));
                                                {
                                                        EditorRect ColorRect = EditorRectCutTop(&Rect, 62.0f);

                                                        EditorUi_ColorEdit(Ui, ColorRect, "Color", Material->BaseColor);
                                                }
                                                EditorDocFloat(Ui, &Rect, "Roughness", &Material->Roughness, 0.0f, 1.0f);
                                                EditorDocFloat(Ui, &Rect, "Metallic", &Material->Metallic, 0.0f, 1.0f);
                                                EditorDocField(Ui, &Rect, "Diffuse", Material->Diffuse, sizeof(Material->Diffuse));
                                                EditorDocField(Ui, &Rect, "Normal", Material->Normal, sizeof(Material->Normal));
                                                EditorDocField(Ui, &Rect, "Rough/Metal", Material->RoughnessMetallic, sizeof(Material->RoughnessMetallic));
                                                Rect.Y += 8.0f;
                                        }
                                }
                                else
                                {
                                        EditorUi_Text(Ui, Rect.X + 4.0f, Rect.Y + 4.0f, "no materials - add one or import from the world", Ui->Fonts.BodySmall, Ui->Theme.TextFaint);
                                        Rect.Y += EDITOR_DOC_ROW;
                                }
                        }
                }

                // Geometry
                {
                        EditorRect Header = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);

                        if (EditorUi_Header(Ui, Header, "Geometry", EDITOR_ICON_CUBE, &GlobalDocument.OpenGeometry))
                        {
                        }
                        if (GlobalDocument.OpenGeometry)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);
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
                                                EditorDocMakePlane(Mesh, Center, Size);
                                                GlobalDocument.SelectedMesh = GlobalDocument.MeshCount - 1;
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
                                                GlobalDocument.SelectedMesh = GlobalDocument.MeshCount - 1;
                                        }
                                }
                                EditorUi_Text(Ui, Row.X + 4.0f, EditorUi_TextY(Row, Ui->Fonts.BodySmall), "procedural shapes", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                                {
                                        U32 I;

                                        for (I = 0; I < GlobalDocument.MeshCount; ++I)
                                        {
                                                C8 Label[96];

                                                snprintf(Label, sizeof(Label), "%s  -  material %u", GlobalDocument.Meshes[I].Name, GlobalDocument.Meshes[I].Material);
                                                EditorUi_PushId(Ui, 0x6E5 + I);
                                                if (EditorUi_Selectable(Ui, EditorRectCutTop(&Rect, EDITOR_DOC_ROW), Label, EDITOR_ICON_CUBE, 0, GlobalDocument.SelectedMesh == I))
                                                {
                                                        GlobalDocument.SelectedMesh = I;
                                                }
                                                EditorUi_PopId(Ui);
                                        }
                                }
                                Rect.Y += 4.0f;
                        }
                }

                // Entities (plain mesh instances and class instances)
                {
                        EditorRect Header = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);

                        if (EditorUi_Header(Ui, Header, "Entities", EDITOR_ICON_SHAPES, &GlobalDocument.OpenEntities))
                        {
                        }
                        if (GlobalDocument.OpenEntities)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);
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
                                                Entity->Mesh = GlobalDocument.SelectedMesh < GlobalDocument.MeshCount
                                                        ? GlobalDocument.SelectedMesh : 0;
                                                GlobalDocument.SelectedEntity = GlobalDocument.EntityCount - 1;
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
                                                Class->Mesh = GlobalDocument.SelectedMesh < GlobalDocument.MeshCount
                                                        ? GlobalDocument.SelectedMesh : 0;
                                                Class->Position[1] = 3.0f;
                                                GlobalDocument.SelectedClass = GlobalDocument.ClassCount - 1;
                                        }
                                }
                                EditorUi_Text(Ui, Row.X + 4.0f, EditorUi_TextY(Row, Ui->Fonts.BodySmall), "mesh instances and entity classes", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                                {
                                        U32 I;

                                        for (I = 0; I < GlobalDocument.EntityCount; ++I)
                                        {
                                                C8 Label[96];

                                                snprintf(Label, sizeof(Label), "%s - mesh %u", GlobalDocument.Entities[I].Name, GlobalDocument.Entities[I].Mesh);
                                                EditorUi_PushId(Ui, 0xE47 + I);
                                                if (EditorUi_Selectable(Ui, EditorRectCutTop(&Rect, EDITOR_DOC_ROW), Label, EDITOR_ICON_CUBE, 0, GlobalDocument.SelectedEntity == I))
                                                {
                                                        GlobalDocument.SelectedEntity = I;
                                                }
                                                EditorUi_PopId(Ui);
                                        }
                                        if (GlobalDocument.SelectedEntity >= GlobalDocument.EntityCount)
                                        {
                                                GlobalDocument.SelectedEntity = GlobalDocument.EntityCount ? GlobalDocument.EntityCount - 1 : 0;
                                        }
                                        if (GlobalDocument.SelectedEntity < GlobalDocument.EntityCount)
                                        {
                                                EditorDocEntity* Entity = &GlobalDocument.Entities[GlobalDocument.SelectedEntity];
                                                F32 Mesh = (F32)Entity->Mesh;

                                                EditorDocField(Ui, &Rect, "Name", Entity->Name, sizeof(Entity->Name));
                                                EditorDocFloat(Ui, &Rect, "Mesh", &Mesh, 0.0f, (F32)GlobalDocument.MeshCount);
                                                Entity->Mesh = (U32)(Mesh + 0.5f);
                                                EditorDocFloat(Ui, &Rect, "X", &Entity->Position[0], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Y", &Entity->Position[1], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Z", &Entity->Position[2], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Yaw", &Entity->Yaw, -3.1416f, 3.1416f);
                                                Rect.Y += 4.0f;
                                        }
                                }
                                {
                                        U32 I;

                                        for (I = 0; I < GlobalDocument.ClassCount; ++I)
                                        {
                                                EditorDocClass* Class = &GlobalDocument.Classes[I];
                                                C8 Label[96];

                                                snprintf(Label, sizeof(Label), "%s - %s", Class->Name, Class->ClassName);
                                                EditorUi_PushId(Ui, 0xC1A5 + I);
                                                if (EditorUi_Selectable(Ui, EditorRectCutTop(&Rect, EDITOR_DOC_ROW), Label, EDITOR_ICON_LIGHTBULB, 0, GlobalDocument.SelectedClass == I))
                                                {
                                                        GlobalDocument.SelectedClass = I;
                                                }
                                                EditorUi_PopId(Ui);
                                        }
                                        if (GlobalDocument.SelectedClass >= GlobalDocument.ClassCount)
                                        {
                                                GlobalDocument.SelectedClass = GlobalDocument.ClassCount ? GlobalDocument.ClassCount - 1 : 0;
                                        }
                                        if (GlobalDocument.SelectedClass < GlobalDocument.ClassCount)
                                        {
                                                EditorDocClass* Class = &GlobalDocument.Classes[GlobalDocument.SelectedClass];
                                                U32 K;
                                                F32 Mesh = (F32)Class->Mesh;

                                                EditorDocField(Ui, &Rect, "Class", Class->ClassName, sizeof(Class->ClassName));
                                                EditorDocField(Ui, &Rect, "Name", Class->Name, sizeof(Class->Name));
                                                EditorDocFloat(Ui, &Rect, "Mesh", &Mesh, 0.0f, (F32)GlobalDocument.MeshCount);
                                                Class->Mesh = (U32)(Mesh + 0.5f);
                                                EditorDocFloat(Ui, &Rect, "X", &Class->Position[0], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Y", &Class->Position[1], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Z", &Class->Position[2], -32.0f, 32.0f);
                                                for (K = 0; K < EDITOR_DOC_PROPERTIES; ++K) // all eight override slots, the height estimate above matches
                                                {
                                                        EditorDocField(Ui, &Rect, K == 0 ? "Property" : " ", Class->Keys[K], sizeof(Class->Keys[K]));
                                                        EditorDocField(Ui, &Rect, "Value", Class->Values[K], sizeof(Class->Values[K]));
                                                }
                                                Rect.Y += 8.0f;
                                        }
                                }
                        }
                }

                // Lights, triggers, spawns
                {
                        EditorRect Header = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);

                        if (EditorUi_Header(Ui, Header, "Lights", EDITOR_ICON_LIGHTBULB, &GlobalDocument.OpenLights))
                        {
                        }
                        if (GlobalDocument.OpenLights)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);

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
                                                GlobalDocument.SelectedLight = GlobalDocument.LightCount - 1;
                                        }
                                }
                                EditorUi_Text(Ui, Row.X + 4.0f, EditorUi_TextY(Row, Ui->Fonts.BodySmall), "static point lights", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                                {
                                        U32 I;

                                        for (I = 0; I < GlobalDocument.LightCount; ++I)
                                        {
                                                C8 Label[96];

                                                snprintf(Label, sizeof(Label), "light %u - %.1f %.1f %.1f", I, GlobalDocument.Lights[I].Position[0],
                                                        GlobalDocument.Lights[I].Position[1], GlobalDocument.Lights[I].Position[2]);
                                                EditorUi_PushId(Ui, 0x116 + I);
                                                if (EditorUi_Selectable(Ui, EditorRectCutTop(&Rect, EDITOR_DOC_ROW), Label, EDITOR_ICON_LIGHTBULB, 0, GlobalDocument.SelectedLight == I))
                                                {
                                                        GlobalDocument.SelectedLight = I;
                                                }
                                                EditorUi_PopId(Ui);
                                        }
                                        if (GlobalDocument.SelectedLight >= GlobalDocument.LightCount)
                                        {
                                                GlobalDocument.SelectedLight = GlobalDocument.LightCount ? GlobalDocument.LightCount - 1 : 0;
                                        }
                                        if (GlobalDocument.SelectedLight < GlobalDocument.LightCount)
                                        {
                                                EditorDocLight* Light = &GlobalDocument.Lights[GlobalDocument.SelectedLight];

                                                EditorDocFloat(Ui, &Rect, "X", &Light->Position[0], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Y", &Light->Position[1], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Z", &Light->Position[2], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "R", &Light->Color[0], 0.0f, 1.0f);
                                                EditorDocFloat(Ui, &Rect, "G", &Light->Color[1], 0.0f, 1.0f);
                                                EditorDocFloat(Ui, &Rect, "B", &Light->Color[2], 0.0f, 1.0f);
                                                EditorDocFloat(Ui, &Rect, "Intensity", &Light->Intensity, 0.0f, 64.0f);
                                                EditorDocFloat(Ui, &Rect, "Radius", &Light->Radius, 0.0f, 64.0f);
                                                Rect.Y += 4.0f;
                                        }
                                }
                        }
                        Header = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);
                        if (EditorUi_Header(Ui, Header, "Triggers", EDITOR_ICON_FLAG, &GlobalDocument.OpenTriggers))
                        {
                        }
                        if (GlobalDocument.OpenTriggers)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);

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
                                                GlobalDocument.SelectedTrigger = GlobalDocument.TriggerCount - 1;
                                        }
                                }
                                EditorUi_Text(Ui, Row.X + 4.0f, EditorUi_TextY(Row, Ui->Fonts.BodySmall), "trigger volumes", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                                {
                                        U32 I;

                                        for (I = 0; I < GlobalDocument.TriggerCount; ++I)
                                        {
                                                C8 Label[96];

                                                snprintf(Label, sizeof(Label), "%s", GlobalDocument.Triggers[I].Name);
                                                EditorUi_PushId(Ui, 0x716 + I);
                                                if (EditorUi_Selectable(Ui, EditorRectCutTop(&Rect, EDITOR_DOC_ROW), Label, EDITOR_ICON_FLAG, 0, GlobalDocument.SelectedTrigger == I))
                                                {
                                                        GlobalDocument.SelectedTrigger = I;
                                                }
                                                EditorUi_PopId(Ui);
                                        }
                                        if (GlobalDocument.SelectedTrigger >= GlobalDocument.TriggerCount)
                                        {
                                                GlobalDocument.SelectedTrigger = GlobalDocument.TriggerCount ? GlobalDocument.TriggerCount - 1 : 0;
                                        }
                                        if (GlobalDocument.SelectedTrigger < GlobalDocument.TriggerCount)
                                        {
                                                EditorDocTrigger* Trigger = &GlobalDocument.Triggers[GlobalDocument.SelectedTrigger];

                                                EditorDocField(Ui, &Rect, "Name", Trigger->Name, sizeof(Trigger->Name));
                                                EditorDocField(Ui, &Rect, "Data", Trigger->Data, sizeof(Trigger->Data));
                                                EditorDocFloat(Ui, &Rect, "Min X", &Trigger->Min[0], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Min Y", &Trigger->Min[1], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Min Z", &Trigger->Min[2], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Max X", &Trigger->Max[0], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Max Y", &Trigger->Max[1], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Max Z", &Trigger->Max[2], -32.0f, 32.0f);
                                                Rect.Y += 4.0f;
                                        }
                                }
                        }
                        Header = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);
                        if (EditorUi_Header(Ui, Header, "Spawns", EDITOR_ICON_CROSSHAIR, &GlobalDocument.OpenSpawns))
                        {
                        }
                        if (GlobalDocument.OpenSpawns)
                        {
                                EditorRect Row = EditorRectCutTop(&Rect, EDITOR_DOC_HEADER);

                                if (EditorUi_Button(Ui, EditorRectCutRight(&Row, 74.0f), "Spawn", EDITOR_ICON_PLUS))
                                {
                                        EditorDocSpawn* Spawn = (EditorDocSpawn*)EditorDocGrow((void**)&GlobalDocument.Spawns,
                                                &GlobalDocument.SpawnCount, &GlobalDocument.SpawnCapacity, (ISize)sizeof(EditorDocSpawn));

                                        if (Spawn != NULL)
                                        {
                                                memset(Spawn, 0, sizeof(*Spawn));
                                                snprintf(Spawn->Name, sizeof(Spawn->Name), "spawn_%u", GlobalDocument.SpawnCount - 1);
                                                Spawn->Position[1] = 1.0f;
                                                GlobalDocument.SelectedSpawn = GlobalDocument.SpawnCount - 1;
                                        }
                                }
                                EditorUi_Text(Ui, Row.X + 4.0f, EditorUi_TextY(Row, Ui->Fonts.BodySmall), "named spawn points", Ui->Fonts.BodySmall, Ui->Theme.TextMuted);
                                {
                                        U32 S;

                                        for (S = 0; S < GlobalDocument.SpawnCount; ++S)
                                        {
                                                C8 Label[96];

                                                snprintf(Label, sizeof(Label), "%s  -  %.1f %.1f %.1f", GlobalDocument.Spawns[S].Name,
                                                        GlobalDocument.Spawns[S].Position[0], GlobalDocument.Spawns[S].Position[1], GlobalDocument.Spawns[S].Position[2]);
                                                EditorUi_PushId(Ui, 0x57A + S);
                                                if (EditorUi_Selectable(Ui, EditorRectCutTop(&Rect, EDITOR_DOC_ROW), Label, EDITOR_ICON_CROSSHAIR, 0, GlobalDocument.SelectedSpawn == S))
                                                {
                                                        GlobalDocument.SelectedSpawn = S;
                                                }
                                                EditorUi_PopId(Ui);
                                        }
                                        if (GlobalDocument.SelectedSpawn >= GlobalDocument.SpawnCount)
                                        {
                                                GlobalDocument.SelectedSpawn = GlobalDocument.SpawnCount ? GlobalDocument.SpawnCount - 1 : 0;
                                        }
                                        if (GlobalDocument.SelectedSpawn < GlobalDocument.SpawnCount)
                                        {
                                                EditorDocSpawn* Spawn = &GlobalDocument.Spawns[GlobalDocument.SelectedSpawn];

                                                EditorDocField(Ui, &Rect, "Name", Spawn->Name, sizeof(Spawn->Name));
                                                EditorDocFloat(Ui, &Rect, "X", &Spawn->Position[0], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Y", &Spawn->Position[1], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Z", &Spawn->Position[2], -32.0f, 32.0f);
                                                EditorDocFloat(Ui, &Rect, "Yaw", &Spawn->Yaw, -3.1416f, 3.1416f);
                                                Rect.Y += 4.0f;
                                        }
                                }
                        }
                }
        }
        EditorUi_EndScroll(Ui);
}
