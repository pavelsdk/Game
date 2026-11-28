/*
        Map.c - module lifetime, map accessors, drawing, trigger tracking and
        the map builder. Format and load pipeline live in MapFormat.c and
        MapLoad.c.
*/

#include "MapInternal.h"

#include <stdarg.h>

MapState GlobalMap;

// Module lifetime

Bool Map_Initialize(const MapParams* Params)
{
        MemoryGpParams GpParams;

        if (GlobalMap.Initialized)
        {
                return true;
        }
        if (!Memory_IsInitialized())
        {
                return false;
        }
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = (Params && Params->Name) ? Params->Name : "map";
        // the gp must serve whole map images (the .pmap file image, the builder
        // mesh copies, the serialized save buffer of real world scenes)
        GpParams.LargeArenaSize = MAP_GP_LARGE_ARENA_BYTES;
        GlobalMap.Gp = MemoryGp_Create(&GpParams);
        if (GlobalMap.Gp == NULL)
        {
                return false;
        }
        GlobalMap.LastError[0] = '\0';
        GlobalMap.Initialized = 1;
        MapEntities_RegisterBuiltIns();
        return true;
}

void Map_Shutdown()
{
        if (!GlobalMap.Initialized)
        {
                return;
        }
        MapEntities_ReleaseRegistry();
        MemoryGp_Destroy(GlobalMap.Gp);
        GlobalMap.Gp = NULL;
        GlobalMap.Initialized = 0;
}

Bool Map_IsInitialized()
{
        return GlobalMap.Initialized != 0;
}

const C8* Map_GetLastError()
{
        return GlobalMap.LastError;
}

// Shared helpers

MemoryGp* MapInternal_Gp()
{
        return GlobalMap.Initialized ? GlobalMap.Gp : NULL;
}

void MapInternal_SetError(const C8* Format, ...)
{
        va_list Arguments;

        va_start(Arguments, Format);
        vsnprintf(GlobalMap.LastError, sizeof(GlobalMap.LastError), Format, Arguments);
        va_end(Arguments);
}

void* MapInternal_GrowArray(void* Data, U32* Capacity, ISize ElementSize)
{
        U32 NewCapacity = *Capacity ? *Capacity * 2 : 16;
        void* NewData = MemoryGp_Alloc(MapInternal_Gp(), (ISize)NewCapacity * ElementSize, MemoryTagAssets);

        if (NewData == NULL)
        {
                return NULL;
        }
        if (Data)
        {
                memcpy(NewData, Data, (ISize)*Capacity * ElementSize);
                MemoryGp_Free(MapInternal_Gp(), Data);
        }
        *Capacity = NewCapacity;
        return NewData;
}

/* Parse one to three whitespace separated floats ("r g b", the Source
* property convention). Parsed entries overwrite Out, missing trailing
* entries keep their value (sscanf semantics without the unsafe CRT call).
* Returns false for a NULL input or when no number could be read. */
Bool MapInternal_ParseVector3(STR Text, F32 Out[3])
{
        const C8* Cursor;
        U32 Parsed;

        if (Text == NULL || Out == NULL)
        {
                return false;
        }
        Cursor = Text;
        Parsed = 0;
        while (Parsed < 3)
        {
                F64 Number;
                C8* End;

                while (*Cursor == ' ' || *Cursor == '\t' || *Cursor == ',')
                {
                        ++Cursor;
                }
                if (*Cursor == '\0')
                {
                        break;
                }
                Number = strtod(Cursor, &End);
                if (End == Cursor)
                {
                        break; // not a number: keep what was parsed so far
                }
                Out[Parsed++] = (F32)Number;
                Cursor = End;
        }
        return Parsed > 0;
}

void MapInternal_TransformBounds(const F32 Transform[16], const RendererVertex* Vertices, U32 VertexCount, F32 Min[3], F32 Max[3])
{
        U32 I;

        if (Vertices == NULL || VertexCount == 0)
        {
                Min[0] = Max[0] = Transform[12];
                Min[1] = Max[1] = Transform[13];
                Min[2] = Max[2] = Transform[14];
                return;
        }

        Min[0] = Max[0] = Transform[0] * Vertices[0].Position[0] + Transform[4] * Vertices[0].Position[1] + Transform[8] * Vertices[0].Position[2] + Transform[12];
        Min[1] = Max[1] = Transform[1] * Vertices[0].Position[0] + Transform[5] * Vertices[0].Position[1] + Transform[9] * Vertices[0].Position[2] + Transform[13];
        Min[2] = Max[2] = Transform[2] * Vertices[0].Position[0] + Transform[6] * Vertices[0].Position[1] + Transform[10] * Vertices[0].Position[2] + Transform[14];
        for (I = 1; I < VertexCount; ++I)
        {
                F32 X = Transform[0] * Vertices[I].Position[0] + Transform[4] * Vertices[I].Position[1] + Transform[8] * Vertices[I].Position[2] + Transform[12];
                F32 Y = Transform[1] * Vertices[I].Position[0] + Transform[5] * Vertices[I].Position[1] + Transform[9] * Vertices[I].Position[2] + Transform[13];
                F32 Z = Transform[2] * Vertices[I].Position[0] + Transform[6] * Vertices[I].Position[1] + Transform[10] * Vertices[I].Position[2] + Transform[14];

                if (X < Min[0]) Min[0] = X;
                if (X > Max[0]) Max[0] = X;
                if (Y < Min[1]) Min[1] = Y;
                if (Y > Max[1]) Max[1] = Y;
                if (Z < Min[2]) Min[2] = Z;
                if (Z > Max[2]) Max[2] = Z;
        }
}

static STR MapGetString(const Map* MapData, U32 Index)
{
        if (MapData == NULL || Index >= MapData->StringCount)
        {
                return "";
        }
        return MapData->StringData + MapData->StringOffsets[Index];
}

STR MapInternal_GetString(const Map* MapData, U32 Index)
{
        return MapGetString(MapData, Index);
}

// Render groups (the "group" property of map entities)

U32 MapInternal_InternGroup(Map* MapData, STR Group)
{
        U32 I;

        if (MapData == NULL || Group == NULL || Group[0] == '\0')
        {
                return 0;
        }
        for (I = 0; I < MapData->GroupCount; ++I)
        {
                if (strcmp(MapData->Groups[I].Name, Group) == 0)
                {
                        return I + 1;
                }
        }
        if (MapData->GroupCount == MapData->GroupCapacity)
        {
                MapData->Groups = (MapGroupData*)MapInternal_GrowArray(MapData->Groups,
                        &MapData->GroupCapacity, (ISize)sizeof(MapGroupData));
                if (MapData->Groups == NULL)
                {
                        return 0;
                }
        }
        snprintf(MapData->Groups[MapData->GroupCount].Name, sizeof(MapData->Groups[0].Name), "%s", Group);
        MapData->Groups[MapData->GroupCount].Hidden = false;
        ++MapData->GroupCount;
        return MapData->GroupCount;
}

Bool Map_SetGroupVisible(Map* MapData, STR Group, Bool Visible)
{
        U32 Id = MapInternal_InternGroup(MapData, Group);

        if (Id == 0)
        {
                return false;
        }
        MapData->Groups[Id - 1].Hidden = !Visible;
        return true;
}

Bool Map_GetGroupVisible(const Map* MapData, STR Group)
{
        U32 I;

        if (MapData == NULL || Group == NULL)
        {
                return true;
        }
        for (I = 0; I < MapData->GroupCount; ++I)
        {
                if (strcmp(MapData->Groups[I].Name, Group) == 0)
                {
                        return !MapData->Groups[I].Hidden;
                }
        }
        return true; // unknown groups render
}

Bool Map_GetEntityGroup(const Map* MapData, U32 Entity, STR* Group)
{
        return MapData != NULL && Map_FindEntityProperty(MapData, Entity, MAP_KEY_GROUP, Group) && Group != NULL && *Group != NULL && (*Group)[0] != '\0';
}

// Map instance

void Map_Destroy(Map* MapData)
{
        MapLoad_DestroyMap(MapData);
}

STR Map_GetPath(const Map* MapData)
{
        return MapData ? MapData->Path : "";
}

void Map_GetBounds(const Map* MapData, F32 Min[3], F32 Max[3])
{
        if (Min)
        {
                Min[0] = MapData ? MapData->Min[0] : 0.0f;
                Min[1] = MapData ? MapData->Min[1] : 0.0f;
                Min[2] = MapData ? MapData->Min[2] : 0.0f;
        }
        if (Max)
        {
                Max[0] = MapData ? MapData->Max[0] : 0.0f;
                Max[1] = MapData ? MapData->Max[1] : 0.0f;
                Max[2] = MapData ? MapData->Max[2] : 0.0f;
        }
}

// Material accessors

U32 Map_GetMaterialCount(const Map* MapData)
{
        return MapData ? MapData->MaterialCount : 0;
}

Bool Map_GetMaterial(const Map* MapData, U32 Index, MapMaterialInfo* Out)
{
        if (MapData == NULL || Out == NULL || Index >= MapData->MaterialCount)
        {
                return false;
        }
        Out->Name = MapGetString(MapData, MapData->Materials[Index].Name);
        memcpy(Out->BaseColor, MapData->Materials[Index].BaseColor, sizeof(Out->BaseColor));
        Out->Roughness = MapData->Materials[Index].Roughness;
        Out->Metallic = MapData->Materials[Index].Metallic;
        Out->Alpha = MapData->Materials[Index].Alpha;
        Out->Flags = MapData->Materials[Index].Flags;
        Out->NoDraw = (MapData->Materials[Index].Flags & MAP_MATERIAL_FLAG_NODRAW) != 0;
        Out->Diffuse = MapGetString(MapData, MapData->Materials[Index].Diffuse);
        Out->Normal = MapGetString(MapData, MapData->Materials[Index].Normal);
        Out->RoughnessMetallic = MapGetString(MapData, MapData->Materials[Index].RoughnessMetallic);
        Out->DiffuseTexture = MapData->Materials[Index].DiffuseTexture;
        Out->NormalTexture = MapData->Materials[Index].NormalTexture;
        Out->RoughnessMetallicTexture = MapData->Materials[Index].RoughnessMetallicTexture;
        return true;
}

Bool Map_FindMaterial(const Map* MapData, STR Name, MapMaterialInfo* Out)
{
        U32 I;

        if (MapData == NULL || Name == NULL)
        {
                return false;
        }
        for (I = 0; I < MapData->MaterialCount; ++I)
        {
                if (strcmp(MapGetString(MapData, MapData->Materials[I].Name), Name) == 0)
                {
                        return Map_GetMaterial(MapData, I, Out);
                }
        }
        return false;
}

U32 Map_GetMeshCount(const Map* MapData)
{
        return MapData ? MapData->MeshCount : 0;
}

STR Map_GetMeshName(const Map* MapData, U32 Mesh)
{
        if (MapData == NULL || Mesh >= MapData->MeshCount)
        {
                return NULL;
        }
        return MapGetString(MapData, MapData->Meshes[Mesh].Name);
}

RendererMesh* Map_GetMeshHandle(const Map* MapData, U32 Mesh)
{
        if (MapData == NULL || Mesh >= MapData->MeshCount)
        {
                return NULL;
        }
        return MapData->Meshes[Mesh].Handle;
}

/* Material index of one mesh, the link the material editor needs to apply
 * live edits to the renderer meshes of a loaded world (Map_GetMeshHandle
 * plus RendererMesh_SetMaterialParams). */
Bool Map_GetMeshMaterial(const Map* MapData, U32 Mesh, U32* Out)
{
        if (MapData == NULL || Mesh >= MapData->MeshCount || Out == NULL)
        {
                return false;
        }
        *Out = MapData->Meshes[Mesh].Material;
        return true;
}

U32 Map_GetEntityCount(const Map* MapData)
{
        return MapData ? MapData->EntityCount : 0;
}

// Entity properties

U32 Map_GetEntityPropertyCount(const Map* MapData, U32 Entity)
{
        if (MapData == NULL || Entity >= MapData->EntityCount)
        {
                return 0;
        }
        return MapData->Entities[Entity].PropertyCount;
}

Bool Map_GetEntityProperty(const Map* MapData, U32 Entity, U32 Property, STR* Key, STR* Value)
{
        const MapEntityData* EntityData;

        if (MapData == NULL || Entity >= MapData->EntityCount)
        {
                return false;
        }
        EntityData = &MapData->Entities[Entity];
        if (Property >= EntityData->PropertyCount)
        {
                return false;
        }
        if (Key)
        {
                *Key = MapGetString(MapData, MapData->Properties[EntityData->PropertyFirst + Property].Key);
        }
        if (Value)
        {
                *Value = MapGetString(MapData, MapData->Properties[EntityData->PropertyFirst + Property].Value);
        }
        return true;
}

Bool Map_FindEntityProperty(const Map* MapData, U32 Entity, STR Key, STR* Value)
{
        const MapEntityData* EntityData;
        U32 I;

        if (MapData == NULL || Entity >= MapData->EntityCount || Key == NULL)
        {
                return false;
        }
        EntityData = &MapData->Entities[Entity];
        for (I = 0; I < EntityData->PropertyCount; ++I)
        {
                if (strcmp(MapGetString(MapData, MapData->Properties[EntityData->PropertyFirst + I].Key), Key) == 0)
                {
                        if (Value)
                        {
                                *Value = MapGetString(MapData, MapData->Properties[EntityData->PropertyFirst + I].Value);
                        }
                        return true;
                }
        }
        return false;
}

Bool Map_GetEntity(const Map* MapData, U32 Index, MapEntityInfo* Out)
{
        if (MapData == NULL || Out == NULL || Index >= MapData->EntityCount)
        {
                return false;
        }
        Out->Mesh = MapData->Entities[Index].Mesh;
        Out->Name = MapGetString(MapData, MapData->Entities[Index].Name);
        memcpy(Out->Transform, MapData->Entities[Index].Transform, sizeof(Out->Transform));
        memcpy(Out->Min, MapData->Entities[Index].Min, sizeof(Out->Min));
        memcpy(Out->Max, MapData->Entities[Index].Max, sizeof(Out->Max));
        return true;
}

U32 Map_GetLightCount(const Map* MapData)
{
        return MapData ? MapData->LightCount + MapData->DynamicLightCount : 0;
}

Bool Map_GetLight(const Map* MapData, U32 Index, RendererLight* Out)
{
        if (MapData == NULL || Out == NULL || Index >= MapData->LightCount + MapData->DynamicLightCount)
        {
                return false;
        }
        if (Index < MapData->LightCount)
        {
                *Out = MapData->Lights[Index];
        }
        else
        {
                *Out = MapData->DynamicLights[Index - MapData->LightCount];
        }
        return true;
}

U32 Map_GetTriggerCount(const Map* MapData)
{
        return MapData ? MapData->TriggerCount : 0;
}

Bool Map_GetTrigger(const Map* MapData, U32 Index, MapTriggerInfo* Out)
{
        if (MapData == NULL || Out == NULL || Index >= MapData->TriggerCount)
        {
                return false;
        }
        Out->Name = MapGetString(MapData, MapData->Triggers[Index].Name);
        Out->Data = MapGetString(MapData, MapData->Triggers[Index].Data);
        memcpy(Out->Min, MapData->Triggers[Index].Min, sizeof(Out->Min));
        memcpy(Out->Max, MapData->Triggers[Index].Max, sizeof(Out->Max));
        return true;
}

Bool Map_FindTrigger(const Map* MapData, STR Name, MapTriggerInfo* Out)
{
        U32 I;

        if (MapData == NULL || Name == NULL)
        {
                return false;
        }
        for (I = 0; I < MapData->TriggerCount; ++I)
        {
                if (strcmp(MapGetString(MapData, MapData->Triggers[I].Name), Name) == 0)
                {
                        return Map_GetTrigger(MapData, I, Out);
                }
        }
        return false;
}

// Trigger properties

U32 Map_GetTriggerPropertyCount(const Map* MapData, U32 Trigger)
{
        if (MapData == NULL || Trigger >= MapData->TriggerCount)
        {
                return 0;
        }
        return MapData->Triggers[Trigger].PropertyCount;
}

Bool Map_GetTriggerProperty(const Map* MapData, U32 Trigger, U32 Property, STR* Key, STR* Value)
{
        const MapTriggerData* TriggerData;

        if (MapData == NULL || Trigger >= MapData->TriggerCount)
        {
                return false;
        }
        TriggerData = &MapData->Triggers[Trigger];
        if (Property >= TriggerData->PropertyCount)
        {
                return false;
        }
        if (Key)
        {
                *Key = MapGetString(MapData, MapData->Properties[TriggerData->PropertyFirst + Property].Key);
        }
        if (Value)
        {
                *Value = MapGetString(MapData, MapData->Properties[TriggerData->PropertyFirst + Property].Value);
        }
        return true;
}

Bool Map_FindTriggerProperty(const Map* MapData, U32 Trigger, STR Key, STR* Value)
{
        const MapTriggerData* TriggerData;
        U32 I;

        if (MapData == NULL || Trigger >= MapData->TriggerCount || Key == NULL)
        {
                return false;
        }
        TriggerData = &MapData->Triggers[Trigger];
        for (I = 0; I < TriggerData->PropertyCount; ++I)
        {
                if (strcmp(MapGetString(MapData, MapData->Properties[TriggerData->PropertyFirst + I].Key), Key) == 0)
                {
                        if (Value)
                        {
                                *Value = MapGetString(MapData, MapData->Properties[TriggerData->PropertyFirst + I].Value);
                        }
                        return true;
                }
        }
        return false;
}

U32 Map_GetSpawnCount(const Map* MapData)
{
        return MapData ? MapData->SpawnCount : 0;
}

Bool Map_GetSpawn(const Map* MapData, U32 Index, MapSpawnInfo* Out)
{
        if (MapData == NULL || Out == NULL || Index >= MapData->SpawnCount)
        {
                return false;
        }
        Out->Name = MapGetString(MapData, MapData->Spawns[Index].Name);
        memcpy(Out->Position, MapData->Spawns[Index].Position, sizeof(Out->Position));
        Out->Yaw = MapData->Spawns[Index].Yaw;
        return true;
}

Bool Map_FindSpawn(const Map* MapData, STR Name, MapSpawnInfo* Out)
{
        U32 I;

        if (MapData == NULL || Name == NULL)
        {
                return false;
        }
        for (I = 0; I < MapData->SpawnCount; ++I)
        {
                if (strcmp(MapGetString(MapData, MapData->Spawns[I].Name), Name) == 0)
                {
                        return Map_GetSpawn(MapData, I, Out);
                }
        }
        return false;
}

// Drawing

static void MapDrawEntity(const Map* MapData, RendererOutput* Output, U32 Entity)
{
        const MapEntityData* Data = &MapData->Entities[Entity];
        const MapMeshData* Mesh = &MapData->Meshes[Data->Mesh];
        RendererMesh* Handle = Mesh->Handle;

        if (Mesh->NoDraw) // the engine nodraw material: solid but invisible
        {
                return;
        }
        if (Data->GroupId != 0 && MapData->Groups[Data->GroupId - 1].Hidden)
        {
                return;
        }
        if (Handle)
        {
                RendererOutput_DrawMesh(Output, Handle, Data->Transform);
        }
}

void Map_Draw(const Map* MapData, RendererOutput* Output)
{
        U32 I;

        if (MapData == NULL || Output == NULL)
        {
                return;
        }
        for (I = 0; I < MapData->EntityCount; ++I)
        {
                MapDrawEntity(MapData, Output, I);
        }
}

// Column-major math matching the renderer: right-handed view, Vulkan NDC
// (y down, depth 0..1).

// One frustum plane as ScaleA * RowA + ScaleB * RowB of the view-projection
// (rows of a column-major matrix m: m[Column * 4 + Row]), normalized.

static void MapFrustumPlane(const F32 ViewProj[16], U32 RowA, F32 ScaleA, U32 RowB, F32 ScaleB, F32 Plane[4])
{
        F32 A = ScaleA * ViewProj[0 * 4 + RowA] + ScaleB * ViewProj[0 * 4 + RowB];
        F32 B = ScaleA * ViewProj[1 * 4 + RowA] + ScaleB * ViewProj[1 * 4 + RowB];
        F32 C = ScaleA * ViewProj[2 * 4 + RowA] + ScaleB * ViewProj[2 * 4 + RowB];
        F32 D = ScaleA * ViewProj[3 * 4 + RowA] + ScaleB * ViewProj[3 * 4 + RowB];
        F32 Length = sqrtf(A * A + B * B + C * C);

        if (Length <= 0.0f)
        {
                Length = 1.0f;
        }
        Plane[0] = A / Length;
        Plane[1] = B / Length;
        Plane[2] = C / Length;
        Plane[3] = D / Length;
}

static void MapFrustumPlanes(const RendererCamera* Camera, F32 Aspect, F32 Planes[6][4])
{
        F32 View[16];
        F32 Proj[16];
        F32 ViewProj[16];
        F32 Forward[3];
        F32 Side[3];
        F32 Up[3];
        F32 Length;
        U32 I;

        Forward[0] = Camera->Target[0] - Camera->Position[0];
        Forward[1] = Camera->Target[1] - Camera->Position[1];
        Forward[2] = Camera->Target[2] - Camera->Position[2];
        Length = sqrtf(Forward[0] * Forward[0] + Forward[1] * Forward[1] + Forward[2] * Forward[2]);
        if (Length > 0.0f)
        {
                Forward[0] /= Length;
                Forward[1] /= Length;
                Forward[2] /= Length;
        }

        // world up, falling back to z+ when the view is vertical
        Up[0] = 0.0f;
        Up[1] = fabsf(Forward[1]) < 0.999f ? 1.0f : 0.0f;
        Up[2] = Up[1] == 0.0f ? 1.0f : 0.0f;

        Side[0] = Forward[1] * Up[2] - Forward[2] * Up[1];
        Side[1] = Forward[2] * Up[0] - Forward[0] * Up[2];
        Side[2] = Forward[0] * Up[1] - Forward[1] * Up[0];
        Length = sqrtf(Side[0] * Side[0] + Side[1] * Side[1] + Side[2] * Side[2]);
        if (Length > 0.0f)
        {
                Side[0] /= Length;
                Side[1] /= Length;
                Side[2] /= Length;
        }
        Up[0] = Side[1] * Forward[2] - Side[2] * Forward[1];
        Up[1] = Side[2] * Forward[0] - Side[0] * Forward[2];
        Up[2] = Side[0] * Forward[1] - Side[1] * Forward[0];

        memset(View, 0, sizeof(View));
        View[0] = Side[0];
        View[4] = Side[1];
        View[8] = Side[2];
        View[12] = -(Side[0] * Camera->Position[0] + Side[1] * Camera->Position[1] + Side[2] * Camera->Position[2]);
        View[1] = Up[0];
        View[5] = Up[1];
        View[9] = Up[2];
        View[13] = -(Up[0] * Camera->Position[0] + Up[1] * Camera->Position[1] + Up[2] * Camera->Position[2]);
        View[2] = -Forward[0];
        View[6] = -Forward[1];
        View[10] = -Forward[2];
        View[14] = Forward[0] * Camera->Position[0] + Forward[1] * Camera->Position[1] + Forward[2] * Camera->Position[2];
        View[15] = 1.0f;

        {
                F32 TanHalf = tanf(Camera->FovYRadians * 0.5f);

                memset(Proj, 0, sizeof(Proj));
                Proj[0] = 1.0f / (Aspect * TanHalf);
                Proj[5] = -1.0f / TanHalf;
                Proj[8] = -Camera->CenterOffset[0]; // the projection center shift, see RendererFrame_WriteUniforms
                Proj[9] = -Camera->CenterOffset[1];
                Proj[10] = Camera->FarZ / (Camera->NearZ - Camera->FarZ);
                Proj[11] = -1.0f;
                Proj[14] = Camera->FarZ * Camera->NearZ / (Camera->NearZ - Camera->FarZ);
        }

        for (I = 0; I < 16; ++I)
        {
                U32 Column = I % 4;
                U32 Row = I / 4;
                U32 K;
                F32 Sum = 0.0f;

                for (K = 0; K < 4; ++K)
                {
                        Sum += Proj[K * 4 + Row] * View[Column * 4 + K];
                }
                ViewProj[Column * 4 + Row] = Sum;
        }

        // clip conditions of the Vulkan NDC: -w<=x<=w, -w<=y<=w, 0<=z<=w
        MapFrustumPlane(ViewProj, 3, 1.0f, 0, 1.0f, Planes[0]); // left: w + x
        MapFrustumPlane(ViewProj, 3, 1.0f, 0, -1.0f, Planes[1]); // right: w - x
        MapFrustumPlane(ViewProj, 3, 1.0f, 1, 1.0f, Planes[2]); // bottom: w + y
        MapFrustumPlane(ViewProj, 3, 1.0f, 1, -1.0f, Planes[3]); // top: w - y
        MapFrustumPlane(ViewProj, 2, 1.0f, 3, 0.0f, Planes[4]); // near: z
        MapFrustumPlane(ViewProj, 3, 1.0f, 2, -1.0f, Planes[5]); // far: w - z
}

void Map_DrawFrustum(const Map* MapData, RendererOutput* Output, const RendererCamera* Camera)
{
        RendererStats Stats;
        F32 Planes[6][4];
        U32* Visible;
        U32 Count;
        U32 I;

        if (MapData == NULL || Output == NULL || Camera == NULL)
        {
                return;
        }
        memset(&Stats, 0, sizeof(Stats));
        if (!RendererOutput_GetStats(Output, &Stats) || Stats.Width == 0 || Stats.Height == 0)
        {
                Map_Draw(MapData, Output);
                return;
        }
        MapFrustumPlanes(Camera, (F32)Stats.Width / (F32)Stats.Height, Planes);
        Count = MapBvh_QueryFrustum(&MapData->Bvh, MapData->Entities, &Planes[0][0], NULL, 0);
        if (Count == 0)
        {
                return;
        }
        Visible = (U32*)MemoryGp_Alloc(MapInternal_Gp(), (ISize)Count * (ISize)sizeof(U32), MemoryTagTemp);
        if (Visible == NULL)
        {
                Map_Draw(MapData, Output);
                return;
        }
        MapBvh_QueryFrustum(&MapData->Bvh, MapData->Entities, &Planes[0][0], Visible, Count);
        for (I = 0; I < Count; ++I)
        {
                MapDrawEntity(MapData, Output, Visible[I]);
        }
        MemoryGp_Free(MapInternal_Gp(), Visible);
}

// Queries

U32 Map_QueryEntitiesBox(const Map* MapData, const F32 Min[3], const F32 Max[3], U32* OutEntities, U32 Cap)
{
        if (MapData == NULL || Min == NULL || Max == NULL)
        {
                return 0;
        }
        return MapBvh_QueryBox(&MapData->Bvh, MapData->Entities, Min, Max, OutEntities, Cap);
}

U32 Map_QueryTriggersBox(const Map* MapData, const F32 Min[3], const F32 Max[3], U32* OutTriggers, U32 Cap)
{
        U32 Found = 0;
        U32 I;

        if (MapData == NULL || Min == NULL || Max == NULL)
        {
                return 0;
        }
        for (I = 0; I < MapData->TriggerCount; ++I)
        {
                const MapTriggerData* Trigger = &MapData->Triggers[I];

                if (Min[0] <= Trigger->Max[0] && Max[0] >= Trigger->Min[0]
                        && Min[1] <= Trigger->Max[1] && Max[1] >= Trigger->Min[1]
                        && Min[2] <= Trigger->Max[2] && Max[2] >= Trigger->Min[2])
                {
                        if (OutTriggers && Found < Cap)
                        {
                                OutTriggers[Found] = I;
                        }
                        ++Found;
                }
        }
        return Found;
}

Bool Map_Raycast(const Map* MapData, const F32 Origin[3], const F32 Direction[3], F32 MaxDistance, MapRaycastHit* Out)
{
        if (MapData == NULL || Origin == NULL || Direction == NULL || MaxDistance <= 0.0f)
        {
                return false;
        }
        return MapBvh_Raycast(&MapData->Bvh, MapData->Entities, Origin, Direction, MaxDistance, Out);
}

// Trigger tracking

struct MapTriggerTracker
{
        U32* Previous; // bitset of the triggers overlapped by the last update
        U32* Current;
        U32 WordCount; // words per bitset
};

MapTriggerTracker* MapTriggerTracker_Create()
{
        MapTriggerTracker* Tracker;

        if (MapInternal_Gp() == NULL)
        {
                return NULL;
        }
        Tracker = (MapTriggerTracker*)MemoryGp_Alloc(MapInternal_Gp(), (ISize)sizeof(MapTriggerTracker), MemoryTagGameplay);
        if (Tracker == NULL)
        {
                return NULL;
        }
        memset(Tracker, 0, sizeof(*Tracker));
        return Tracker;
}

void MapTriggerTracker_Destroy(MapTriggerTracker* Tracker)
{
        if (Tracker == NULL)
        {
                return;
        }
        if (Tracker->Previous)
        {
                MemoryGp_Free(MapInternal_Gp(), Tracker->Previous);
        }
        if (Tracker->Current)
        {
                MemoryGp_Free(MapInternal_Gp(), Tracker->Current);
        }
        MemoryGp_Free(MapInternal_Gp(), Tracker);
}

void MapTriggerTracker_Reset(MapTriggerTracker* Tracker)
{
        if (Tracker == NULL)
        {
                return;
        }
        if (Tracker->Previous)
        {
                memset(Tracker->Previous, 0, (USize)Tracker->WordCount * sizeof(U32));
        }
}

Bool MapTriggerTracker_Update(MapTriggerTracker* Tracker, Map* MapData, const F32 Min[3], const F32 Max[3], MapTriggerEventFn EventFn, void* UserData)
{
        U32 WordCount;
        U32 I;

        if (Tracker == NULL || MapData == NULL || Min == NULL || Max == NULL)
        {
                return false;
        }
        WordCount = (MapData->TriggerCount + 31) / 32;
        if (WordCount == 0)
        {
                return true;
        }
        if (WordCount != Tracker->WordCount)
        {
                // a different map (or a first update): the state starts empty
                if (Tracker->Previous)
                {
                        MemoryGp_Free(MapInternal_Gp(), Tracker->Previous);
                }
                if (Tracker->Current)
                {
                        MemoryGp_Free(MapInternal_Gp(), Tracker->Current);
                }
                Tracker->Previous = (U32*)MemoryGp_Alloc(MapInternal_Gp(), (ISize)WordCount * (ISize)sizeof(U32), MemoryTagGameplay);
                Tracker->Current = (U32*)MemoryGp_Alloc(MapInternal_Gp(), (ISize)WordCount * (ISize)sizeof(U32), MemoryTagGameplay);
                if (Tracker->Previous == NULL || Tracker->Current == NULL)
                {
                        if (Tracker->Previous)
                        {
                                MemoryGp_Free(MapInternal_Gp(), Tracker->Previous);
                        }
                        if (Tracker->Current)
                        {
                                MemoryGp_Free(MapInternal_Gp(), Tracker->Current);
                        }
                        Tracker->Previous = NULL;
                        Tracker->Current = NULL;
                        Tracker->WordCount = 0;
                        return false;
                }
                memset(Tracker->Previous, 0, (USize)WordCount * sizeof(U32));
                Tracker->WordCount = WordCount;
        }
        memset(Tracker->Current, 0, (USize)WordCount * sizeof(U32));
        for (I = 0; I < MapData->TriggerCount; ++I)
        {
                const MapTriggerData* Trigger = &MapData->Triggers[I];

                if (Min[0] <= Trigger->Max[0] && Max[0] >= Trigger->Min[0]
                        && Min[1] <= Trigger->Max[1] && Max[1] >= Trigger->Min[1]
                        && Min[2] <= Trigger->Max[2] && Max[2] >= Trigger->Min[2])
                {
                        Tracker->Current[I / 32] |= 1u << (I % 32);
                }
        }
        if (EventFn)
        {
                for (I = 0; I < MapData->TriggerCount; ++I)
                {
                        Bool Now = (Tracker->Current[I / 32] & (1u << (I % 32))) != 0;
                        Bool Before = (Tracker->Previous[I / 32] & (1u << (I % 32))) != 0;

                        if (Now != Before)
                        {
                                EventFn(UserData, MapData, I, Now);
                        }
                }
        }
        memcpy(Tracker->Previous, Tracker->Current, (USize)WordCount * sizeof(U32));
        return true;
}

// Map builder

static U32 MapBuilderAddString(MapBuilder* Builder, STR Text)
{
        U32 Length = 0;
        MapBuilderString* Entry;

        if (Text)
        {
                while (Text[Length] != '\0' && Length < MAP_MAX_STRING)
                {
                        ++Length;
                }
        }
        if (Builder->StringCount == Builder->StringCapacity)
        {
                Builder->Strings = (MapBuilderString*)MapInternal_GrowArray(Builder->Strings, &Builder->StringCapacity, (ISize)sizeof(MapBuilderString));
                if (Builder->Strings == NULL)
                {
                        return (U32)-1;
                }
        }
        Entry = &Builder->Strings[Builder->StringCount];
        Entry->Text = (C8*)MemoryGp_Alloc(MapInternal_Gp(), (ISize)Length + 1, MemoryTagAssets);
        if (Entry->Text == NULL)
        {
                return (U32)-1;
        }
        if (Length)
        {
                memcpy(Entry->Text, Text, Length);
        }
        Entry->Text[Length] = '\0';
        Entry->Length = Length;
        return Builder->StringCount++;
}

MapBuilder* MapBuilder_Create()
{
        MapBuilder* Builder;
        U32 Empty;

        if (MapInternal_Gp() == NULL)
        {
                return NULL;
        }
        Builder = (MapBuilder*)MemoryGp_Alloc(MapInternal_Gp(), (ISize)sizeof(MapBuilder), MemoryTagAssets);
        if (Builder == NULL)
        {
                return NULL;
        }
        memset(Builder, 0, sizeof(*Builder));

        // string 0 is the shared empty string, every optional name maps to it
        Empty = MapBuilderAddString(Builder, "");
        if (Empty != 0)
        {
                MemoryGp_Free(MapInternal_Gp(), Builder);
                return NULL;
        }
        return Builder;
}

void MapBuilder_Destroy(MapBuilder* Builder)
{
        U32 I;

        if (Builder == NULL)
        {
                return;
        }
        for (I = 0; I < Builder->StringCount; ++I)
        {
                MemoryGp_Free(MapInternal_Gp(), Builder->Strings[I].Text);
        }
        for (I = 0; I < Builder->MeshCount; ++I)
        {
                if (Builder->Meshes[I].Vertices)
                {
                        MemoryGp_Free(MapInternal_Gp(), Builder->Meshes[I].Vertices);
                }
                if (Builder->Meshes[I].Indices)
                {
                        MemoryGp_Free(MapInternal_Gp(), Builder->Meshes[I].Indices);
                }
        }
        if (Builder->Strings)
        {
                MemoryGp_Free(MapInternal_Gp(), Builder->Strings);
        }
        if (Builder->Meshes)
        {
                MemoryGp_Free(MapInternal_Gp(), Builder->Meshes);
        }
        if (Builder->Materials)
        {
                MemoryGp_Free(MapInternal_Gp(), Builder->Materials);
        }
        if (Builder->Entities)
        {
                MemoryGp_Free(MapInternal_Gp(), Builder->Entities);
        }
        if (Builder->Lights)
        {
                MemoryGp_Free(MapInternal_Gp(), Builder->Lights);
        }
        if (Builder->Triggers)
        {
                MemoryGp_Free(MapInternal_Gp(), Builder->Triggers);
        }
        if (Builder->Spawns)
        {
                MemoryGp_Free(MapInternal_Gp(), Builder->Spawns);
        }
        if (Builder->PropertyPairs)
        {
                MemoryGp_Free(MapInternal_Gp(), Builder->PropertyPairs);
        }
        MemoryGp_Free(MapInternal_Gp(), Builder);
}

/* Grow one builder table to hold at least Capacity entries (doubling arrays
* grow again from there, so a reserve is a hint, not a limit). */

static Bool MapBuilderReserveTable(void** Data, U32* Capacity, ISize ElementSize, U32 CapacityWanted)
{
        void* NewData;

        if (*Capacity >= CapacityWanted)
        {
                return true;
        }
        NewData = MemoryGp_Alloc(MapInternal_Gp(), (ISize)CapacityWanted * ElementSize, MemoryTagAssets);
        if (NewData == NULL)
        {
                return false;
        }
        if (*Data)
        {
                memcpy(NewData, *Data, (ISize)*Capacity * ElementSize);
                MemoryGp_Free(MapInternal_Gp(), *Data);
        }
        *Data = NewData;
        *Capacity = CapacityWanted;
        return true;
}

Bool MapBuilder_Reserve(MapBuilder* Builder, U32 Materials, U32 Meshes, U32 Entities, U32 Properties)
{
        Bool Ok = true;

        if (Builder == NULL)
        {
                return false;
        }
        if (Materials > Builder->MaterialCapacity)
        {
                Ok = MapBuilderReserveTable((void**)&Builder->Materials, &Builder->MaterialCapacity,
                        (ISize)sizeof(MapBuilderMaterial), Materials) && Ok;
        }
        if (Meshes > Builder->MeshCapacity)
        {
                Ok = MapBuilderReserveTable((void**)&Builder->Meshes, &Builder->MeshCapacity,
                        (ISize)sizeof(MapBuilderMesh), Meshes) && Ok;
        }
        if (Entities > Builder->EntityCapacity)
        {
                Ok = MapBuilderReserveTable((void**)&Builder->Entities, &Builder->EntityCapacity,
                        (ISize)sizeof(MapBuilderEntity), Entities) && Ok;
        }
        if (Properties > Builder->PropertyCapacity)
        {
                Ok = MapBuilderReserveTable((void**)&Builder->PropertyPairs, &Builder->PropertyCapacity,
                        (ISize)sizeof(MapBuilderProperty), Properties) && Ok;
        }
        return Ok;
}

Bool MapBuilder_AddMaterial(MapBuilder* Builder, const MapMaterialDefinition* Params, U32* IndexOut)
{
        MapBuilderMaterial* Entry;
        U32 Name;

        if (Builder == NULL || Params == NULL)
        {
                return false;
        }
        Name = MapBuilderAddString(Builder, Params->Name);
        if (Name == (U32)-1)
        {
                return false;
        }
        if (Builder->MaterialCount == Builder->MaterialCapacity)
        {
                Builder->Materials = (MapBuilderMaterial*)MapInternal_GrowArray(Builder->Materials, &Builder->MaterialCapacity, (ISize)sizeof(MapBuilderMaterial));
                if (Builder->Materials == NULL)
                {
                        return false;
                }
        }
        Entry = &Builder->Materials[Builder->MaterialCount];
        memset(Entry, 0, sizeof(*Entry));
        Entry->Name = Name;
        Entry->Flags = Params->Flags;
        Entry->Diffuse = MapBuilderAddString(Builder, Params->Diffuse);
        Entry->Normal = MapBuilderAddString(Builder, Params->Normal);
        Entry->RoughnessMetallic = MapBuilderAddString(Builder, Params->RoughnessMetallic);
        if (Entry->Diffuse == (U32)-1 || Entry->Normal == (U32)-1 || Entry->RoughnessMetallic == (U32)-1)
        {
                return false;
        }
        memcpy(Entry->BaseColor, Params->BaseColor, sizeof(Entry->BaseColor));
        Entry->Roughness = Params->Roughness;
        Entry->Metallic = Params->Metallic;
        Entry->Alpha = Params->Alpha;
        if (IndexOut)
        {
                *IndexOut = Builder->MaterialCount;
        }
        ++Builder->MaterialCount;
        return true;
}

Bool MapBuilder_AddMesh(MapBuilder* Builder, const MapMeshDefinition* Params, U32* IndexOut)
{
        MapBuilderMesh* Entry;
        U32 Name;
        U32 I;

        if (Builder == NULL || Params == NULL || Params->Material >= Builder->MaterialCount
                || Params->Vertices == NULL || Params->VertexCount == 0
                || Params->Indices == NULL || Params->IndexCount == 0)
        {
                return false;
        }
        for (I = 0; I < Params->IndexCount; ++I)
        {
                if (Params->Indices[I] >= Params->VertexCount)
                {
                        return false;
                }
        }
        Name = MapBuilderAddString(Builder, Params->Name);
        if (Name == (U32)-1)
        {
                return false;
        }
        if (Builder->MeshCount == Builder->MeshCapacity)
        {
                Builder->Meshes = (MapBuilderMesh*)MapInternal_GrowArray(Builder->Meshes, &Builder->MeshCapacity, (ISize)sizeof(MapBuilderMesh));
                if (Builder->Meshes == NULL)
                {
                        return false;
                }
        }
        Entry = &Builder->Meshes[Builder->MeshCount];
        memset(Entry, 0, sizeof(*Entry));
        Entry->Vertices = (RendererVertex*)MemoryGp_Alloc(MapInternal_Gp(), (ISize)Params->VertexCount * (ISize)sizeof(RendererVertex), MemoryTagAssets);
        Entry->Indices = (U32*)MemoryGp_Alloc(MapInternal_Gp(), (ISize)Params->IndexCount * (ISize)sizeof(U32), MemoryTagAssets);
        if (Entry->Vertices == NULL || Entry->Indices == NULL)
        {
                if (Entry->Vertices)
                {
                        MemoryGp_Free(MapInternal_Gp(), Entry->Vertices);
                }
                if (Entry->Indices)
                {
                        MemoryGp_Free(MapInternal_Gp(), Entry->Indices);
                }
                return false;
        }
        memcpy(Entry->Vertices, Params->Vertices, (USize)Params->VertexCount * sizeof(RendererVertex));
        memcpy(Entry->Indices, Params->Indices, (USize)Params->IndexCount * sizeof(U32));
        Entry->Name = Name;
        Entry->Material = Params->Material;
        Entry->VertexCount = Params->VertexCount;
        Entry->IndexCount = Params->IndexCount;
        if (IndexOut)
        {
                *IndexOut = Builder->MeshCount;
        }
        ++Builder->MeshCount;
        return true;
}

/* Intern the key/value pairs of one definition into the flat property
* storage; FirstOut receives the start index the definition records. */

static Bool MapBuilderAddProperties(MapBuilder* Builder, const MapPropertyDefinition* Properties, U32 Count, U32* FirstOut)
{
        U32 First;
        U32 I;

        if (Count == 0)
        {
                *FirstOut = 0;
                return true;
        }
        if (Properties == NULL)
        {
                return false;
        }
        while (Builder->PropertyCount + Count > Builder->PropertyCapacity)
        {
                Builder->PropertyPairs = (MapBuilderProperty*)MapInternal_GrowArray(Builder->PropertyPairs,
                        &Builder->PropertyCapacity, (ISize)sizeof(MapBuilderProperty));
                if (Builder->PropertyPairs == NULL)
                {
                        return false;
                }
        }
        First = Builder->PropertyCount;
        for (I = 0; I < Count; ++I)
        {
                U32 Key = MapBuilderAddString(Builder, Properties[I].Key);
                U32 Value = MapBuilderAddString(Builder, Properties[I].Value);

                if (Key == (U32)-1 || Value == (U32)-1)
                {
                        return false; // the interned strings are freed by the builder destroy
                }
                Builder->PropertyPairs[First + I].Key = Key;
                Builder->PropertyPairs[First + I].Value = Value;
        }
        Builder->PropertyCount += Count;
        *FirstOut = First;
        return true;
}

Bool MapBuilder_AddEntity(MapBuilder* Builder, const MapEntityDefinition* Params, U32* IndexOut)
{
        MapBuilderEntity* Entry;
        U32 Name;
        U32 PropertyFirst;
        U32 I;

        if (Builder == NULL || Params == NULL || Params->Mesh >= Builder->MeshCount
                || (Params->Properties == NULL && Params->PropertyCount != 0))
        {
                return false;
        }
        for (I = 0; I < 16; ++I)
        {
                if (!isfinite(Params->Transform[I]))
                {
                        return false;
                }
        }
        if (!MapBuilderAddProperties(Builder, Params->Properties, Params->PropertyCount, &PropertyFirst))
        {
                return false;
        }
        Name = MapBuilderAddString(Builder, Params->Name);
        if (Name == (U32)-1)
        {
                return false;
        }
        if (Builder->EntityCount == Builder->EntityCapacity)
        {
                Builder->Entities = (MapBuilderEntity*)MapInternal_GrowArray(Builder->Entities, &Builder->EntityCapacity, (ISize)sizeof(MapBuilderEntity));
                if (Builder->Entities == NULL)
                {
                        return false;
                }
        }
        Entry = &Builder->Entities[Builder->EntityCount];
        Entry->Mesh = Params->Mesh;
        Entry->Name = Name;
        Entry->PropertyFirst = PropertyFirst;
        Entry->PropertyCount = Params->PropertyCount;
        memcpy(Entry->Transform, Params->Transform, sizeof(Entry->Transform));
        if (IndexOut)
        {
                *IndexOut = Builder->EntityCount;
        }
        ++Builder->EntityCount;
        return true;
}

Bool MapBuilder_AddLight(MapBuilder* Builder, const RendererLight* Light, U32* IndexOut)
{
        RendererLight* Entry;

        if (Builder == NULL || Light == NULL)
        {
                return false;
        }
        if (Builder->LightCount == Builder->LightCapacity)
        {
                Builder->Lights = (RendererLight*)MapInternal_GrowArray(Builder->Lights, &Builder->LightCapacity, (ISize)sizeof(RendererLight));
                if (Builder->Lights == NULL)
                {
                        return false;
                }
        }
        Entry = &Builder->Lights[Builder->LightCount];
        *Entry = *Light;
        if (IndexOut)
        {
                *IndexOut = Builder->LightCount;
        }
        ++Builder->LightCount;
        return true;
}

Bool MapBuilder_AddTrigger(MapBuilder* Builder, const MapTriggerDefinition* Params, U32* IndexOut)
{
        MapBuilderTrigger* Entry;
        U32 Name;
        U32 Data;
        U32 PropertyFirst;

        if (Builder == NULL || Params == NULL)
        {
                return false;
        }
        if (!MapBuilderAddProperties(Builder, Params->Properties, Params->PropertyCount, &PropertyFirst))
        {
                return false;
        }
        Name = MapBuilderAddString(Builder, Params->Name);
        if (Name == (U32)-1)
        {
                return false;
        }
        Data = MapBuilderAddString(Builder, Params->Data);
        if (Data == (U32)-1)
        {
                return false;
        }
        if (Builder->TriggerCount == Builder->TriggerCapacity)
        {
                Builder->Triggers = (MapBuilderTrigger*)MapInternal_GrowArray(Builder->Triggers, &Builder->TriggerCapacity, (ISize)sizeof(MapBuilderTrigger));
                if (Builder->Triggers == NULL)
                {
                        return false;
                }
        }
        Entry = &Builder->Triggers[Builder->TriggerCount];
        Entry->Name = Name;
        Entry->Data = Data;
        Entry->PropertyFirst = PropertyFirst;
        Entry->PropertyCount = Params->PropertyCount;
        memcpy(Entry->Min, Params->Min, sizeof(Entry->Min));
        memcpy(Entry->Max, Params->Max, sizeof(Entry->Max));
        if (IndexOut)
        {
                *IndexOut = Builder->TriggerCount;
        }
        ++Builder->TriggerCount;
        return true;
}

Bool MapBuilder_AddSpawn(MapBuilder* Builder, const MapSpawnDefinition* Params, U32* IndexOut)
{
        MapBuilderSpawn* Entry;
        U32 Name;

        if (Builder == NULL || Params == NULL)
        {
                return false;
        }
        Name = MapBuilderAddString(Builder, Params->Name);
        if (Name == (U32)-1)
        {
                return false;
        }
        if (Builder->SpawnCount == Builder->SpawnCapacity)
        {
                Builder->Spawns = (MapBuilderSpawn*)MapInternal_GrowArray(Builder->Spawns, &Builder->SpawnCapacity, (ISize)sizeof(MapBuilderSpawn));
                if (Builder->Spawns == NULL)
                {
                        return false;
                }
        }
        Entry = &Builder->Spawns[Builder->SpawnCount];
        Entry->Name = Name;
        memcpy(Entry->Position, Params->Position, sizeof(Entry->Position));
        Entry->Yaw = Params->Yaw;
        if (IndexOut)
        {
                *IndexOut = Builder->SpawnCount;
        }
        ++Builder->SpawnCount;
        return true;
}

/* Place one entity template the Source way: light classes compile into the
* light table, player start classes into the spawn table, every other class
* becomes a map entity that carries "classname" and the merged properties
* (Mesh is the geometry brush or instance it is placed on, ignored for the
* compiled categories). */
Bool MapBuilder_AddClassEntity(MapBuilder* Builder, STR ClassName, STR Name, const F32 Transform[16], U32 Mesh, const MapPropertyDefinition* Extra, U32 ExtraCount)
{
        MapEntityClassInfo Info;
        MapPropertyDefinition* Merged = NULL;
        U32 MergedCount = 0;
        U32 Capacity;
        U32 I;
        Bool Ok = false;

        if (Builder == NULL || ClassName == NULL || Transform == NULL)
        {
                return false;
        }
        if (!MapEntities_FindClass(ClassName, &Info))
        {
                MapInternal_SetError("entity class '%s' is not registered", ClassName);
                return false;
        }
        if (Extra == NULL && ExtraCount != 0)
        {
                return false;
        }
        if (Info.Category == MapEntityCategoryLight)
        {
                RendererLight Light;

                if (!MapEntities_CompileLight(ClassName, Extra, ExtraCount, &Transform[12], &Light))
                {
                        return false;
                }
                Ok = MapBuilder_AddLight(Builder, &Light, NULL);
                goto Cleanup;
        }
        if (Info.Category == MapEntityCategoryPlayer)
        {
                MapSpawnDefinition Spawn;
                STR Value = NULL;

                memset(&Spawn, 0, sizeof(Spawn));
                Spawn.Name = Name;
                Spawn.Position[0] = Transform[12];
                Spawn.Position[1] = Transform[13];
                Spawn.Position[2] = Transform[14];
                Spawn.Yaw = 0.0f;
                if (MapEntities_FindClassProperty(ClassName, MAP_KEY_YAW, &Value))
                {
                        Spawn.Yaw = (F32)strtod(Value, NULL);
                }
                Ok = MapBuilder_AddSpawn(Builder, &Spawn, NULL);
                goto Cleanup;
        }
        if (Mesh >= Builder->MeshCount)
        {
                MapInternal_SetError("entity class '%s' needs a valid mesh index", ClassName);
                return false;
        }
        Capacity = Info.PropertyCount + ExtraCount + 1;
        Merged = (MapPropertyDefinition*)MemoryGp_Alloc(MapInternal_Gp(),
                (ISize)Capacity * (ISize)sizeof(MapPropertyDefinition), MemoryTagTemp);
        if (Merged == NULL)
        {
                MapInternal_SetError("class entity allocation failed");
                return false;
        }
        if (!MapEntities_CompileProperties(ClassName, Extra, ExtraCount, Merged + 1, Capacity - 1, &MergedCount))
        {
                goto Cleanup;
        }
        Merged[0].Key = MAP_KEY_CLASSNAME;
        Merged[0].Value = Info.Name;
        for (I = 0; I < MergedCount; ++I) // drop a duplicated classname override
        {
                if (strcmp(Merged[1 + I].Key, MAP_KEY_CLASSNAME) == 0)
                {
                        memcpy(&Merged[1 + I], &Merged[1 + MergedCount - 1], sizeof(Merged[0]));
                        --MergedCount;
                        break;
                }
        }
        {
                MapEntityDefinition Entity;

                memset(&Entity, 0, sizeof(Entity));
                Entity.Name = Name;
                Entity.Mesh = Mesh;
                memcpy(Entity.Transform, Transform, sizeof(Entity.Transform));
                Entity.Properties = Merged;
                Entity.PropertyCount = 1 + MergedCount;
                Ok = MapBuilder_AddEntity(Builder, &Entity, NULL);
        }

Cleanup:
        MemoryGp_Free(MapInternal_Gp(), Merged);
        return Ok;
}

Bool MapBuilder_Save(const MapBuilder* Builder, STR Path)
{
        return MapFormat_Save(Builder, Path);
}

Bool Map_WriteMaterials(STR SourcePath, STR DestinationPath, const MapMaterialDefinition* Materials, U32 Count)
{
        return MapFormat_WriteMaterials(SourcePath, DestinationPath, Materials, Count);
}
