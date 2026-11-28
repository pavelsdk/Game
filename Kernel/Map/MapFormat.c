/*
        MapFormat.c - the .pmap binary format: whole-file reader with full
        validation and the in-memory writer behind MapBuilder_Save.
*/

#include "MapInternal.h"

#include <stdarg.h>
#include <ctype.h>

/*
        On-disk layout (little endian; every offset is absolute from the file
        start; the header and the mesh entry are padded to keep the 8-byte
        fields naturally aligned):

        MapFileHeader   magic "PMAP", version, counts, table offsets
        String table    MapFileString[Count]: U32 length + raw bytes
        Material table  MapFileMaterial[Count]: shared material parameters
        Mesh table      MapFileMesh[Count]: geometry plus a material index
        Entity table    MapFileEntity[Count]
        Light table     MapFileLight[Count]
        Trigger table   MapFileTrigger[Count]
        Spawn table     MapFileSpawn[Count]
        Property table  MapFileProperty[Count]: shared key/value pairs of
                        entities and triggers (two string indices each)
        Blob region     vertex and index data of every mesh, 16-byte aligned
*/

typedef struct MapFileHeader
{
        U32 Magic;
        U32 Version;
        U32 Flags; // reserved, always 0
        U32 StringCount;
        U32 MaterialCount;
        U32 MeshCount;
        U32 EntityCount;
        U32 LightCount;
        U32 TriggerCount;
        U32 SpawnCount;
        U32 PropertyCount;
        U32 Pad; // keeps the offsets 8-aligned, always 0
        U64 StringTableOffset;
        U64 MaterialTableOffset;
        U64 MeshTableOffset;
        U64 EntityTableOffset;
        U64 LightTableOffset;
        U64 TriggerTableOffset;
        U64 SpawnTableOffset;
        U64 PropertyTableOffset;
        U64 BlobRegionOffset;
} MapFileHeader;

typedef struct MapFileMaterial
{
        U32 Name;
        U32 Flags;
        U32 Diffuse; // string index of the diffuse texture path
        U32 Normal; // string index of the normal map path
        U32 RoughnessMetallic; // string index of the packed roughness/metallic path
        F32 BaseColor[3];
        F32 Roughness;
        F32 Metallic;
        F32 Alpha;
} MapFileMaterial;

typedef struct MapFileMesh
{
        U32 Name;
        U32 Material;
        U32 VertexCount;
        U32 IndexCount;
        U64 VertexOffset;
        U64 IndexOffset;
} MapFileMesh;

typedef struct MapFileEntity
{
        U32 Mesh;
        U32 Name;
        U32 PropertyFirst; // range into the property table
        U32 PropertyCount;
        F32 Transform[16];
} MapFileEntity;

typedef struct MapFileLight
{
        F32 Position[3];
        F32 Color[3];
        F32 Intensity;
        F32 Radius;
} MapFileLight;

typedef struct MapFileTrigger
{
        U32 Name;
        U32 Data;
        U32 PropertyFirst; // range into the property table
        U32 PropertyCount;
        F32 Min[3];
        F32 Max[3];
} MapFileTrigger;

typedef struct MapFileSpawn
{
        U32 Name;
        F32 Position[3];
        F32 Yaw;
} MapFileSpawn;

typedef struct MapFileProperty
{
        U32 Key; // string index
        U32 Value; // string index
} MapFileProperty;

_Static_assert(sizeof(MapFileHeader) == 120, "MapFileHeader layout");
_Static_assert(sizeof(MapFileMaterial) == 44, "MapFileMaterial layout");
_Static_assert(sizeof(MapFileMesh) == 32, "MapFileMesh layout");
_Static_assert(sizeof(MapFileEntity) == 80, "MapFileEntity layout");
_Static_assert(sizeof(MapFileLight) == 32, "MapFileLight layout");
_Static_assert(sizeof(MapFileTrigger) == 40, "MapFileTrigger layout");
_Static_assert(sizeof(MapFileSpawn) == 20, "MapFileSpawn layout");
_Static_assert(sizeof(MapFileProperty) == 8, "MapFileProperty layout");

// Reader helpers

static void MapFormatError(C8* Error, ISize ErrorCap, const C8* Format, ...)
{
        va_list Arguments;

        if (Error == NULL || ErrorCap <= 0)
        {
                return;
        }
        va_start(Arguments, Format);
        vsnprintf(Error, (USize)ErrorCap, Format, Arguments);
        va_end(Arguments);
}

static Bool MapFormatFinite(const F32* Values, U32 Count)
{
        U32 I;

        for (I = 0; I < Count; ++I)
        {
                if (!isfinite(Values[I]))
                {
                        return false;
                }
        }
        return true;
}

static Bool MapFormatTableFits(U64 Offset, U64 Count, U64 EntrySize, U64 FileSize)
{
        return Offset <= FileSize && Count * EntrySize <= FileSize - Offset;
}

static Bool MapFormatEqualsNoCase(STR A, STR B)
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

// Reader

Map* MapFormat_Load(STR Path, C8* Error, ISize ErrorCap)
{
        MemoryGp* Gp = MapInternal_Gp();
        MapFileHeader Header;
        Map* MapData;
        void* FileData = NULL;
        ISize FileSize = 0;
        U64 StringBytes;
        U64 Cursor;
        U32 I;

        if (Error && ErrorCap > 0)
        {
                Error[0] = '\0';
        }
        if (Gp == NULL)
        {
                MapFormatError(Error, ErrorCap, "map module is not initialized");
                return NULL;
        }
        if (!FileSystem_IsInitialized())
        {
                MapFormatError(Error, ErrorCap, "file system module is not initialized");
                return NULL;
        }
        if (Path == NULL || Path[0] == '\0')
        {
                MapFormatError(Error, ErrorCap, "invalid path");
                return NULL;
        }
        if (!FileSystem_ReadFile(Gp, Path, &FileSize, &FileData, MemoryTagAssets) || FileData == NULL || FileSize < (ISize)sizeof(MapFileHeader))
        {
                MapFormatError(Error, ErrorCap, "'%s' is missing, unreadable or truncated", Path);
                if (FileData)
                {
                        MemoryGp_Free(Gp, FileData);
                }
                return NULL;
        }
        memcpy(&Header, FileData, sizeof(Header));
        if (Header.Magic != MAP_FORMAT_MAGIC)
        {
                MapFormatError(Error, ErrorCap, "'%s' is not a %s map", Path, MAP_EXTENSION);
                MemoryGp_Free(Gp, FileData);
                return NULL;
        }
        if (Header.Version != MAP_FORMAT_VERSION)
        {
                MapFormatError(Error, ErrorCap, "'%s' is map format version %u, expected %u", Path, Header.Version, MAP_FORMAT_VERSION);
                MemoryGp_Free(Gp, FileData);
                return NULL;
        }
        if (Header.Flags != 0)
        {
                MapFormatError(Error, ErrorCap, "'%s' uses unknown map flags %u", Path, Header.Flags);
                MemoryGp_Free(Gp, FileData);
                return NULL;
        }
        if (Header.Pad != 0)
        {
                MapFormatError(Error, ErrorCap, "'%s' has a corrupt header (pad)", Path);
                MemoryGp_Free(Gp, FileData);
                return NULL;
        }
        if (!MapFormatTableFits(Header.StringTableOffset, Header.StringCount, 4, (U64)FileSize)
                || !MapFormatTableFits(Header.MaterialTableOffset, Header.MaterialCount, sizeof(MapFileMaterial), (U64)FileSize)
                || !MapFormatTableFits(Header.MeshTableOffset, Header.MeshCount, sizeof(MapFileMesh), (U64)FileSize)
                || !MapFormatTableFits(Header.EntityTableOffset, Header.EntityCount, sizeof(MapFileEntity), (U64)FileSize)
                || !MapFormatTableFits(Header.LightTableOffset, Header.LightCount, sizeof(MapFileLight), (U64)FileSize)
                || !MapFormatTableFits(Header.TriggerTableOffset, Header.TriggerCount, sizeof(MapFileTrigger), (U64)FileSize)
                || !MapFormatTableFits(Header.SpawnTableOffset, Header.SpawnCount, sizeof(MapFileSpawn), (U64)FileSize)
                || !MapFormatTableFits(Header.PropertyTableOffset, Header.PropertyCount, sizeof(MapFileProperty), (U64)FileSize)
                || Header.BlobRegionOffset > (U64)FileSize)
        {
                MapFormatError(Error, ErrorCap, "'%s' has a corrupt header", Path);
                MemoryGp_Free(Gp, FileData);
                return NULL;
        }

        MapData = (Map*)MemoryGp_Alloc(Gp, (ISize)sizeof(Map), MemoryTagAssets);
        if (MapData == NULL)
        {
                MapFormatError(Error, ErrorCap, "map allocation failed");
                MemoryGp_Free(Gp, FileData);
                return NULL;
        }
        memset(MapData, 0, sizeof(*MapData));
        snprintf(MapData->Path, sizeof(MapData->Path), "%s", Path);
        MapData->FileData = (U8*)FileData;
        MapData->FileSize = FileSize;
        MapData->InstanceFreeHead = MAP_INSTANCE_NO_SLOT; // 0 is a valid slot

        // Strings: one NUL-terminated copy plus an offset per string.

        StringBytes = 0;
        Cursor = Header.StringTableOffset;
        for (I = 0; I < Header.StringCount; ++I)
        {
                U32 Length;

                if (Cursor + 4 > (U64)FileSize)
                {
                        MapFormatError(Error, ErrorCap, "'%s' has a corrupt string table", Path);
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                memcpy(&Length, (const U8*)FileData + Cursor, sizeof(Length));
                Cursor += 4;
                if (Cursor + Length > (U64)FileSize)
                {
                        MapFormatError(Error, ErrorCap, "'%s' has a corrupt string table", Path);
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                StringBytes += Length + 1;
                Cursor += Length;
        }
        MapData->StringCount = Header.StringCount;
        if (Header.StringCount)
        {
                U64 Read = Header.StringTableOffset;
                U32 Write = 0;
                U32 S;

                MapData->StringData = (C8*)MemoryGp_Alloc(Gp, (ISize)StringBytes, MemoryTagAssets);
                MapData->StringOffsets = (U32*)MemoryGp_Alloc(Gp,
                        ((ISize)Header.StringCount + 1) * (ISize)sizeof(U32), MemoryTagAssets);
                if (MapData->StringData == NULL || MapData->StringOffsets == NULL)
                {
                        MapFormatError(Error, ErrorCap, "string table allocation failed");
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                for (S = 0; S < Header.StringCount; ++S)
                {
                        U32 Length;

                        memcpy(&Length, (const U8*)FileData + Read, sizeof(Length));
                        Read += 4;
                        MapData->StringOffsets[S] = Write;
                        memcpy(MapData->StringData + Write, (const U8*)FileData + Read, Length);
                        Write += Length;
                        MapData->StringData[Write] = '\0';
                        ++Write;
                        Read += Length;
                }
                MapData->StringOffsets[Header.StringCount] = Write;
        }

        // Materials: straight copies after validation.

        MapData->MaterialCount = Header.MaterialCount;
        if (Header.MaterialCount)
        {
                MapData->Materials = (MapMaterialData*)MemoryGp_Alloc(Gp,
                        (ISize)Header.MaterialCount * (ISize)sizeof(MapMaterialData), MemoryTagAssets);
                if (MapData->Materials == NULL)
                {
                        MapFormatError(Error, ErrorCap, "material table allocation failed");
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                for (I = 0; I < Header.MaterialCount; ++I)
                {
                        MapFileMaterial File;

                        memcpy(&File, (const U8*)FileData + Header.MaterialTableOffset + (U64)I * sizeof(MapFileMaterial), sizeof(File));
                        if (File.Name >= Header.StringCount || File.Diffuse >= Header.StringCount
                                || File.Normal >= Header.StringCount || File.RoughnessMetallic >= Header.StringCount
                                || !MapFormatFinite(File.BaseColor, 3) || !isfinite(File.Roughness) || !isfinite(File.Metallic) || !isfinite(File.Alpha))
                        {
                                MapFormatError(Error, ErrorCap, "'%s' material %u is invalid", Path, I);
                                MapLoad_DestroyMap(MapData);
                                return NULL;
                        }
                        memset(&MapData->Materials[I], 0, sizeof(MapData->Materials[I])); // the texture handles upload later
                        MapData->Materials[I].Name = File.Name;
                        MapData->Materials[I].Diffuse = File.Diffuse;
                        MapData->Materials[I].Normal = File.Normal;
                        MapData->Materials[I].RoughnessMetallic = File.RoughnessMetallic;
                        MapData->Materials[I].Flags = File.Flags;
                        memcpy(MapData->Materials[I].BaseColor, File.BaseColor, sizeof(File.BaseColor));
                        MapData->Materials[I].Roughness = File.Roughness;
                        MapData->Materials[I].Metallic = File.Metallic;
                        MapData->Materials[I].Alpha = File.Alpha;
                }
        }

        // Meshes: entries plus the blob pointers validated against the file.

        MapData->MeshCount = Header.MeshCount;
        if (Header.MeshCount)
        {
                MapData->Meshes = (MapMeshData*)MemoryGp_Alloc(Gp,
                        (ISize)Header.MeshCount * (ISize)sizeof(MapMeshData), MemoryTagAssets);
                if (MapData->Meshes == NULL)
                {
                        MapFormatError(Error, ErrorCap, "mesh table allocation failed");
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                memset(MapData->Meshes, 0, (ISize)Header.MeshCount * (ISize)sizeof(MapMeshData));
        }
        for (I = 0; I < Header.MeshCount; ++I)
        {
                MapFileMesh File;
                MapMeshData* Mesh = &MapData->Meshes[I];
                U64 VertexBytes;
                U64 IndexBytes;
                U32 K;

                memcpy(&File, (const U8*)FileData + Header.MeshTableOffset + (U64)I * sizeof(MapFileMesh), sizeof(File));
                if (File.Name >= Header.StringCount || File.Material >= Header.MaterialCount
                        || File.VertexCount == 0 || File.IndexCount == 0)
                {
                        MapFormatError(Error, ErrorCap, "'%s' mesh %u is invalid", Path, I);
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                VertexBytes = (U64)File.VertexCount * (U64)sizeof(RendererVertex);
                IndexBytes = (U64)File.IndexCount * (U64)sizeof(U32);
                if (File.VertexOffset < Header.BlobRegionOffset || File.VertexOffset % 16 != 0
                        || File.IndexOffset < Header.BlobRegionOffset || File.IndexOffset % 4 != 0
                        || VertexBytes > (U64)FileSize - File.VertexOffset || IndexBytes > (U64)FileSize - File.IndexOffset)
                {
                        MapFormatError(Error, ErrorCap, "'%s' mesh %u has a corrupt vertex or index blob", Path, I);
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                {
                        const U32* Indices = (const U32*)((const U8*)FileData + File.IndexOffset);

                        for (K = 0; K < File.IndexCount; ++K)
                        {
                                if (Indices[K] >= File.VertexCount)
                                {
                                        MapFormatError(Error, ErrorCap, "'%s' mesh %u index %u is out of range", Path, I, K);
                                        MapLoad_DestroyMap(MapData);
                                        return NULL;
                                }
                        }
                }
                Mesh->Name = File.Name;
                Mesh->Material = File.Material;
                Mesh->VertexCount = File.VertexCount;
                Mesh->IndexCount = File.IndexCount;
                Mesh->Vertices = (const RendererVertex*)((const U8*)FileData + File.VertexOffset);
                Mesh->Indices = (const U32*)((const U8*)FileData + File.IndexOffset);
        }

        // Nodraw meshes (a material flag, or the engine built-in material
        // name for maps authored before the flag existed) render nothing but
        // stay solid for the queries and the ray cast.

        for (I = 0; I < Header.MeshCount; ++I)
        {
                STR MaterialName = MapInternal_GetString(MapData, MapData->Materials[MapData->Meshes[I].Material].Name);

                MapData->Meshes[I].NoDraw = (MapData->Materials[MapData->Meshes[I].Material].Flags & MAP_MATERIAL_FLAG_NODRAW) != 0
                        || MapFormatEqualsNoCase(MaterialName, MAP_BUILTIN_MATERIAL_NODRAW)
                        || MapFormatEqualsNoCase(MaterialName, "nodraw");
        }

        // Entities: entries plus the exact world bounds of the placed mesh.

        MapData->EntityCount = Header.EntityCount;
        if (Header.EntityCount)
        {
                MapData->Entities = (MapEntityData*)MemoryGp_Alloc(Gp,
                        (ISize)Header.EntityCount * (ISize)sizeof(MapEntityData), MemoryTagAssets);
                if (MapData->Entities == NULL)
                {
                        MapFormatError(Error, ErrorCap, "entity table allocation failed");
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                memset(MapData->Entities, 0, (ISize)Header.EntityCount * (ISize)sizeof(MapEntityData));
        }
        for (I = 0; I < Header.EntityCount; ++I)
        {
                MapFileEntity File;
                MapEntityData* Entity = &MapData->Entities[I];

                memcpy(&File, (const U8*)FileData + Header.EntityTableOffset + (U64)I * sizeof(MapFileEntity), sizeof(File));
                if (File.Mesh >= Header.MeshCount || File.Name >= Header.StringCount || !MapFormatFinite(File.Transform, 16)
                        || File.PropertyFirst > Header.PropertyCount || File.PropertyCount > Header.PropertyCount - File.PropertyFirst)
                {
                        MapFormatError(Error, ErrorCap, "'%s' entity %u is invalid", Path, I);
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                Entity->Mesh = File.Mesh;
                Entity->Name = File.Name;
                Entity->PropertyFirst = File.PropertyFirst;
                Entity->PropertyCount = File.PropertyCount;
                memcpy(Entity->Transform, File.Transform, sizeof(File.Transform));
                MapInternal_TransformBounds(Entity->Transform,
                        MapData->Meshes[File.Mesh].Vertices, MapData->Meshes[File.Mesh].VertexCount,
                        Entity->Min, Entity->Max);
                if (I == 0)
                {
                        memcpy(MapData->Min, Entity->Min, sizeof(Entity->Min));
                        memcpy(MapData->Max, Entity->Max, sizeof(Entity->Max));
                }
                else
                {
                        U32 Axis;

                        for (Axis = 0; Axis < 3; ++Axis)
                        {
                                if (Entity->Min[Axis] < MapData->Min[Axis])
                                {
                                        MapData->Min[Axis] = Entity->Min[Axis];
                                }
                                if (Entity->Max[Axis] > MapData->Max[Axis])
                                {
                                        MapData->Max[Axis] = Entity->Max[Axis];
                                }
                        }
                }
        }

        // Lights, triggers and spawns: straight copies after validation.

        MapData->LightCount = Header.LightCount;
        if (Header.LightCount)
        {
                MapData->Lights = (RendererLight*)MemoryGp_Alloc(Gp,
                        (ISize)Header.LightCount * (ISize)sizeof(RendererLight), MemoryTagAssets);
                if (MapData->Lights == NULL)
                {
                        MapFormatError(Error, ErrorCap, "light table allocation failed");
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                for (I = 0; I < Header.LightCount; ++I)
                {
                        MapFileLight File;

                        memcpy(&File, (const U8*)FileData + Header.LightTableOffset + (U64)I * sizeof(MapFileLight), sizeof(File));
                        if (!MapFormatFinite(&File.Position[0], 8))
                        {
                                MapFormatError(Error, ErrorCap, "'%s' light %u is invalid", Path, I);
                                MapLoad_DestroyMap(MapData);
                                return NULL;
                        }
                        memcpy(&MapData->Lights[I], &File, sizeof(RendererLight));
                }
        }

        MapData->TriggerCount = Header.TriggerCount;
        if (Header.TriggerCount)
        {
                MapData->Triggers = (MapTriggerData*)MemoryGp_Alloc(Gp,
                        (ISize)Header.TriggerCount * (ISize)sizeof(MapTriggerData), MemoryTagAssets);
                if (MapData->Triggers == NULL)
                {
                        MapFormatError(Error, ErrorCap, "trigger table allocation failed");
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                for (I = 0; I < Header.TriggerCount; ++I)
                {
                        MapFileTrigger File;

                        memcpy(&File, (const U8*)FileData + Header.TriggerTableOffset + (U64)I * sizeof(MapFileTrigger), sizeof(File));
                        {
                                U32 Axis;

                                for (Axis = 0; Axis < 3; ++Axis)
                                {
                                        if (File.Min[Axis] > File.Max[Axis])
                                        {
                                                F32 Swap = File.Min[Axis];

                                                File.Min[Axis] = File.Max[Axis];
                                                File.Max[Axis] = Swap; // an inverted trigger box breaks every overlap query
                                        }
                                }
                        }
                        if (File.Name >= Header.StringCount || File.Data >= Header.StringCount || !MapFormatFinite(File.Min, 3) || !MapFormatFinite(File.Max, 3)
                                || File.PropertyFirst > Header.PropertyCount || File.PropertyCount > Header.PropertyCount - File.PropertyFirst)
                        {
                                MapFormatError(Error, ErrorCap, "'%s' trigger %u is invalid", Path, I);
                                MapLoad_DestroyMap(MapData);
                                return NULL;
                        }
                        MapData->Triggers[I].Name = File.Name;
                        MapData->Triggers[I].Data = File.Data;
                        MapData->Triggers[I].PropertyFirst = File.PropertyFirst;
                        MapData->Triggers[I].PropertyCount = File.PropertyCount;
                        memcpy(MapData->Triggers[I].Min, File.Min, sizeof(File.Min));
                        memcpy(MapData->Triggers[I].Max, File.Max, sizeof(File.Max));
                }
        }

        MapData->SpawnCount = Header.SpawnCount;
        if (Header.SpawnCount)
        {
                MapData->Spawns = (MapSpawnData*)MemoryGp_Alloc(Gp,
                        (ISize)Header.SpawnCount * (ISize)sizeof(MapSpawnData), MemoryTagAssets);
                if (MapData->Spawns == NULL)
                {
                        MapFormatError(Error, ErrorCap, "spawn table allocation failed");
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                for (I = 0; I < Header.SpawnCount; ++I)
                {
                        MapFileSpawn File;

                        memcpy(&File, (const U8*)FileData + Header.SpawnTableOffset + (U64)I * sizeof(MapFileSpawn), sizeof(File));
                        if (File.Name >= Header.StringCount || !MapFormatFinite(File.Position, 3) || !isfinite(File.Yaw))
                        {
                                MapFormatError(Error, ErrorCap, "'%s' spawn %u is invalid", Path, I);
                                MapLoad_DestroyMap(MapData);
                                return NULL;
                        }
                        MapData->Spawns[I].Name = File.Name;
                        memcpy(MapData->Spawns[I].Position, File.Position, sizeof(File.Position));
                        MapData->Spawns[I].Yaw = File.Yaw;
                }
        }

        // Properties: shared key/value pairs, validated against the strings.

        MapData->PropertyCount = Header.PropertyCount;
        if (Header.PropertyCount)
        {
                MapData->Properties = (MapPropertyData*)MemoryGp_Alloc(Gp,
                        (ISize)Header.PropertyCount * (ISize)sizeof(MapPropertyData), MemoryTagAssets);
                if (MapData->Properties == NULL)
                {
                        MapFormatError(Error, ErrorCap, "property table allocation failed");
                        MapLoad_DestroyMap(MapData);
                        return NULL;
                }
                for (I = 0; I < Header.PropertyCount; ++I)
                {
                        MapFileProperty File;

                        memcpy(&File, (const U8*)FileData + Header.PropertyTableOffset + (U64)I * sizeof(MapFileProperty), sizeof(File));
                        if (File.Key >= Header.StringCount || File.Value >= Header.StringCount)
                        {
                                MapFormatError(Error, ErrorCap, "'%s' property %u is invalid", Path, I);
                                MapLoad_DestroyMap(MapData);
                                return NULL;
                        }
                        MapData->Properties[I].Key = File.Key;
                        MapData->Properties[I].Value = File.Value;
                }
        }

        if (!MapBvh_Build(&MapData->Bvh, MapData->Entities, MapData->EntityCount))
        {
                MapFormatError(Error, ErrorCap, "bvh allocation failed");
                MapLoad_DestroyMap(MapData);
                return NULL;
        }
        return MapData;
}

// Writer

static U64 MapFormatAlign(U64 Value, U64 Alignment)
{
        return (Value + Alignment - 1) / Alignment * Alignment;
}

Bool MapFormat_Save(const MapBuilder* Builder, STR Path)
{
        MemoryGp* Gp = MapInternal_Gp();
        MapFileHeader Header;
        MapFileMesh* MeshEntries;
        U8* Buffer;
        ISize BufferSize;
        U64 StringBytes;
        U64 Offset;
        U64 Write;
        U32 I;
        Bool Result;

        if (Gp == NULL)
        {
                MapInternal_SetError("map module is not initialized");
                return false;
        }
        if (Builder == NULL || Path == NULL || Path[0] == '\0')
        {
                MapInternal_SetError("invalid builder or path");
                return false;
        }
        for (I = 0; I < Builder->EntityCount; ++I)
        {
                if (Builder->Entities[I].Mesh >= Builder->MeshCount)
                {
                        MapInternal_SetError("entity %u references mesh %u of %u", I, Builder->Entities[I].Mesh, Builder->MeshCount);
                        return false;
                }
        }
        for (I = 0; I < Builder->MeshCount; ++I)
        {
                if (Builder->Meshes[I].Material >= Builder->MaterialCount)
                {
                        MapInternal_SetError("mesh %u references material %u of %u", I, Builder->Meshes[I].Material, Builder->MaterialCount);
                        return false;
                }
        }

        MeshEntries = NULL;
        if (Builder->MeshCount)
        {
                MeshEntries = (MapFileMesh*)MemoryGp_Alloc(Gp,
                        (ISize)Builder->MeshCount * (ISize)sizeof(MapFileMesh), MemoryTagTemp);
                if (MeshEntries == NULL)
                {
                        MapInternal_SetError("mesh table allocation failed");
                        return false;
                }
        }

        // Layout pass: table offsets, then the 16-aligned blob region.

        StringBytes = 0;
        for (I = 0; I < Builder->StringCount; ++I)
        {
                StringBytes += 4 + Builder->Strings[I].Length;
        }
        memset(&Header, 0, sizeof(Header));
        Header.Magic = MAP_FORMAT_MAGIC;
        Header.Version = MAP_FORMAT_VERSION;
        Header.StringCount = Builder->StringCount;
        Header.MaterialCount = Builder->MaterialCount;
        Header.MeshCount = Builder->MeshCount;
        Header.EntityCount = Builder->EntityCount;
        Header.LightCount = Builder->LightCount;
        Header.TriggerCount = Builder->TriggerCount;
        Header.SpawnCount = Builder->SpawnCount;
        Header.PropertyCount = Builder->PropertyCount;
        Header.StringTableOffset = sizeof(MapFileHeader);
        Header.MaterialTableOffset = MapFormatAlign(Header.StringTableOffset + StringBytes, 8);
        Header.MeshTableOffset = Header.MaterialTableOffset + (U64)Builder->MaterialCount * sizeof(MapFileMaterial);
        Header.EntityTableOffset = Header.MeshTableOffset + (U64)Builder->MeshCount * sizeof(MapFileMesh);
        Header.LightTableOffset = Header.EntityTableOffset + (U64)Builder->EntityCount * sizeof(MapFileEntity);
        Header.TriggerTableOffset = Header.LightTableOffset + (U64)Builder->LightCount * sizeof(MapFileLight);
        Header.SpawnTableOffset = Header.TriggerTableOffset + (U64)Builder->TriggerCount * sizeof(MapFileTrigger);
        Header.PropertyTableOffset = Header.SpawnTableOffset + (U64)Builder->SpawnCount * sizeof(MapFileSpawn);
        Header.BlobRegionOffset = MapFormatAlign(Header.PropertyTableOffset + (U64)Builder->PropertyCount * sizeof(MapFileProperty), 16);

        Offset = Header.BlobRegionOffset;
        for (I = 0; I < Builder->MeshCount; ++I)
        {
                const MapBuilderMesh* Mesh = &Builder->Meshes[I];
                MapFileMesh* Entry = &MeshEntries[I];

                memset(Entry, 0, sizeof(*Entry));
                Entry->Name = Mesh->Name;
                Entry->Material = Mesh->Material;
                Entry->VertexCount = Mesh->VertexCount;
                Entry->IndexCount = Mesh->IndexCount;
                Entry->VertexOffset = MapFormatAlign(Offset, 16);
                Entry->IndexOffset = MapFormatAlign(Entry->VertexOffset + (U64)Mesh->VertexCount * sizeof(RendererVertex), 4);
                Offset = Entry->IndexOffset + (U64)Mesh->IndexCount * sizeof(U32);
        }

        BufferSize = (ISize)Offset;
        Buffer = (U8*)MemoryGp_Alloc(Gp, BufferSize, MemoryTagTemp);
        if (Buffer == NULL)
        {
                if (MeshEntries)
                {
                        MemoryGp_Free(Gp, MeshEntries);
                }
                MapInternal_SetError("map file allocation failed");
                return false;
        }
        memset(Buffer, 0, (USize)BufferSize);

        Write = 0;
        memcpy(Buffer + Write, &Header, sizeof(Header));
        Write = Header.StringTableOffset;
        for (I = 0; I < Builder->StringCount; ++I)
        {
                memcpy(Buffer + Write, &Builder->Strings[I].Length, sizeof(U32));
                Write += 4;
                memcpy(Buffer + Write, Builder->Strings[I].Text, Builder->Strings[I].Length);
                Write += Builder->Strings[I].Length;
        }
        Write = Header.MaterialTableOffset;
        for (I = 0; I < Builder->MaterialCount; ++I)
        {
                MapFileMaterial Entry;

                memset(&Entry, 0, sizeof(Entry));
                Entry.Name = Builder->Materials[I].Name;
                Entry.Flags = Builder->Materials[I].Flags;
                Entry.Diffuse = Builder->Materials[I].Diffuse;
                Entry.Normal = Builder->Materials[I].Normal;
                Entry.RoughnessMetallic = Builder->Materials[I].RoughnessMetallic;
                memcpy(Entry.BaseColor, Builder->Materials[I].BaseColor, sizeof(Entry.BaseColor));
                Entry.Roughness = Builder->Materials[I].Roughness;
                Entry.Metallic = Builder->Materials[I].Metallic;
                Entry.Alpha = Builder->Materials[I].Alpha;
                memcpy(Buffer + Write, &Entry, sizeof(Entry));
                Write += sizeof(Entry);
        }
        Write = Header.MeshTableOffset;
        if (Builder->MeshCount)
        {
                memcpy(Buffer + Write, MeshEntries, (USize)Builder->MeshCount * sizeof(MapFileMesh));
                Write += (U64)Builder->MeshCount * sizeof(MapFileMesh);
        }
        Write = Header.EntityTableOffset;
        for (I = 0; I < Builder->EntityCount; ++I)
        {
                MapFileEntity Entry;

                memset(&Entry, 0, sizeof(Entry));
                Entry.Mesh = Builder->Entities[I].Mesh;
                Entry.Name = Builder->Entities[I].Name;
                Entry.PropertyFirst = Builder->Entities[I].PropertyFirst;
                Entry.PropertyCount = Builder->Entities[I].PropertyCount;
                memcpy(Entry.Transform, Builder->Entities[I].Transform, sizeof(Entry.Transform));
                memcpy(Buffer + Write, &Entry, sizeof(Entry));
                Write += sizeof(Entry);
        }
        Write = Header.LightTableOffset;
        for (I = 0; I < Builder->LightCount; ++I)
        {
                MapFileLight Entry;

                memcpy(&Entry, &Builder->Lights[I], sizeof(Entry));
                memcpy(Buffer + Write, &Entry, sizeof(Entry));
                Write += sizeof(Entry);
        }
        Write = Header.TriggerTableOffset;
        for (I = 0; I < Builder->TriggerCount; ++I)
        {
                MapFileTrigger Entry;

                memset(&Entry, 0, sizeof(Entry));
                Entry.Name = Builder->Triggers[I].Name;
                Entry.Data = Builder->Triggers[I].Data;
                Entry.PropertyFirst = Builder->Triggers[I].PropertyFirst;
                Entry.PropertyCount = Builder->Triggers[I].PropertyCount;
                memcpy(Entry.Min, Builder->Triggers[I].Min, sizeof(Entry.Min));
                memcpy(Entry.Max, Builder->Triggers[I].Max, sizeof(Entry.Max));
                memcpy(Buffer + Write, &Entry, sizeof(Entry));
                Write += sizeof(Entry);
        }
        Write = Header.SpawnTableOffset;
        for (I = 0; I < Builder->SpawnCount; ++I)
        {
                MapFileSpawn Entry;

                memset(&Entry, 0, sizeof(Entry));
                Entry.Name = Builder->Spawns[I].Name;
                memcpy(Entry.Position, Builder->Spawns[I].Position, sizeof(Entry.Position));
                Entry.Yaw = Builder->Spawns[I].Yaw;
                memcpy(Buffer + Write, &Entry, sizeof(Entry));
                Write += sizeof(Entry);
        }
        Write = Header.PropertyTableOffset;
        for (I = 0; I < Builder->PropertyCount; ++I)
        {
                MapFileProperty Entry;

                Entry.Key = Builder->PropertyPairs[I].Key;
                Entry.Value = Builder->PropertyPairs[I].Value;
                memcpy(Buffer + Write, &Entry, sizeof(Entry));
                Write += sizeof(Entry);
        }
        for (I = 0; I < Builder->MeshCount; ++I)
        {
                memcpy(Buffer + MeshEntries[I].VertexOffset, Builder->Meshes[I].Vertices,
                        (USize)Builder->Meshes[I].VertexCount * sizeof(RendererVertex));
                memcpy(Buffer + MeshEntries[I].IndexOffset, Builder->Meshes[I].Indices,
                        (USize)Builder->Meshes[I].IndexCount * sizeof(U32));
        }

        Result = FileSystem_WriteFileAtomic(Path, Buffer, BufferSize);
        MemoryGp_Free(Gp, Buffer);
        if (MeshEntries)
        {
                MemoryGp_Free(Gp, MeshEntries);
        }
        if (!Result)
        {
                MapInternal_SetError("writing '%s' failed", Path);
                return false;
        }
        return true;
}

// Material table rewrite (Map_WriteMaterials): read the source whole, swap
// the material table, carry every other table and the blob region over byte
// for byte and rebase the mesh blob offsets.

Bool MapFormat_WriteMaterials(STR SourcePath, STR DestinationPath, const MapMaterialDefinition* Materials, U32 Count)
{
        MemoryGp* Gp = MapInternal_Gp();
        MapFileHeader Header;
        MapFileHeader NewHeader;
        MapFileMaterial* MaterialEntries = NULL;
        void* FileData = NULL;
        U8* Buffer;
        ISize FileSize = 0;
        ISize BufferSize;
        U64 StringBytes;
        U64 NewStringBytes;
        U64 BlobBytes;
        U64 BlobDelta;
        U64 Write;
        U32 NewStringCount;
        U32 EmptyIndex;
        U32 AppendIndex;
        U32 I;
        U32 E;
        Bool Result;

        if (Gp == NULL)
        {
                MapInternal_SetError("map module is not initialized");
                return false;
        }
        if (!FileSystem_IsInitialized())
        {
                MapInternal_SetError("file system module is not initialized");
                return false;
        }
        if (SourcePath == NULL || SourcePath[0] == '\0' || DestinationPath == NULL || DestinationPath[0] == '\0')
        {
                MapInternal_SetError("invalid path");
                return false;
        }
        if (Materials == NULL && Count > 0)
        {
                MapInternal_SetError("invalid material list");
                return false;
        }
        for (I = 0; I < Count; ++I)
        {
                const MapMaterialDefinition* Material = &Materials[I];
                STR Fields[4];
                U32 Fi;

                Fields[0] = Material->Name ? Material->Name : "";
                Fields[1] = Material->Diffuse ? Material->Diffuse : "";
                Fields[2] = Material->Normal ? Material->Normal : "";
                Fields[3] = Material->RoughnessMetallic ? Material->RoughnessMetallic : "";
                for (Fi = 0; Fi < 4; ++Fi)
                {
                        if (strlen(Fields[Fi]) >= MAP_MAX_STRING)
                        {
                                MapInternal_SetError("material %u carries a name or path longer than %u", I, MAP_MAX_STRING);
                                return false;
                        }
                }
                if (!MapFormatFinite(Material->BaseColor, 3)
                        || !MapFormatFinite(&Material->Roughness, 1)
                        || !MapFormatFinite(&Material->Metallic, 1)
                        || !MapFormatFinite(&Material->Alpha, 1))
                {
                        MapInternal_SetError("material %u carries non-finite values", I);
                        return false;
                }
        }
        if (!FileSystem_ReadFile(Gp, SourcePath, &FileSize, &FileData, MemoryTagTemp) || FileData == NULL || FileSize < (ISize)sizeof(MapFileHeader))
        {
                MapInternal_SetError("'%s' is missing, unreadable or truncated", SourcePath);
                if (FileData)
                {
                        MemoryGp_Free(Gp, FileData);
                }
                return false;
        }
        memcpy(&Header, FileData, sizeof(Header));
        if (Header.Magic != MAP_FORMAT_MAGIC || Header.Version != MAP_FORMAT_VERSION || Header.Flags != 0
                || !MapFormatTableFits(Header.StringTableOffset, Header.StringCount, 4, (U64)FileSize)
                || !MapFormatTableFits(Header.MaterialTableOffset, Header.MaterialCount, sizeof(MapFileMaterial), (U64)FileSize)
                || !MapFormatTableFits(Header.MeshTableOffset, Header.MeshCount, sizeof(MapFileMesh), (U64)FileSize)
                || !MapFormatTableFits(Header.EntityTableOffset, Header.EntityCount, sizeof(MapFileEntity), (U64)FileSize)
                || !MapFormatTableFits(Header.LightTableOffset, Header.LightCount, sizeof(MapFileLight), (U64)FileSize)
                || !MapFormatTableFits(Header.TriggerTableOffset, Header.TriggerCount, sizeof(MapFileTrigger), (U64)FileSize)
                || !MapFormatTableFits(Header.SpawnTableOffset, Header.SpawnCount, sizeof(MapFileSpawn), (U64)FileSize)
                || !MapFormatTableFits(Header.PropertyTableOffset, Header.PropertyCount, sizeof(MapFileProperty), (U64)FileSize)
                || Header.BlobRegionOffset > (U64)FileSize)
        {
                MapInternal_SetError("'%s' is not a valid %s map", SourcePath, MAP_EXTENSION);
                MemoryGp_Free(Gp, FileData);
                return false;
        }
        if (Count < Header.MaterialCount)
        {
                MapInternal_SetError("%u materials cannot replace the %u the meshes of '%s' reference",
                        Count, Header.MaterialCount, SourcePath);
                MemoryGp_Free(Gp, FileData);
                return false;
        }

        /* Appended strings: every non-empty material name and texture path,
        * plus one shared empty string for the absent slots (the loader reads
        * an empty string as an absent texture). The count pass and the write
        * pass below walk the same fields the same way. */
        NewStringCount = 0;
        NewStringBytes = 0;
        for (I = 0; I < Count; ++I)
        {
                STR Fields[4];
                U32 F;

                Fields[0] = Materials[I].Name ? Materials[I].Name : "";
                Fields[1] = Materials[I].Diffuse ? Materials[I].Diffuse : "";
                Fields[2] = Materials[I].Normal ? Materials[I].Normal : "";
                Fields[3] = Materials[I].RoughnessMetallic ? Materials[I].RoughnessMetallic : "";
                for (F = 0; F < 4; ++F)
                {
                        if (Fields[F][0] != '\0')
                        {
                                ++NewStringCount;
                                NewStringBytes += 4 + (U64)strlen(Fields[F]);
                        }
                }
        }
        ++NewStringCount; // the shared empty string
        NewStringBytes += 4;
        EmptyIndex = Header.StringCount + NewStringCount - 1;
        AppendIndex = Header.StringCount;

        MaterialEntries = (MapFileMaterial*)MemoryGp_Alloc(Gp, (ISize)Count * (ISize)sizeof(MapFileMaterial), MemoryTagTemp);
        if (MaterialEntries == NULL)
        {
                MapInternal_SetError("material table allocation failed");
                MemoryGp_Free(Gp, FileData);
                return false;
        }

        // Layout pass mirroring MapFormat_Save.
        StringBytes = Header.MaterialTableOffset - Header.StringTableOffset; // the source string table size
        memset(&NewHeader, 0, sizeof(NewHeader));
        NewHeader.Magic = MAP_FORMAT_MAGIC;
        NewHeader.Version = MAP_FORMAT_VERSION;
        NewHeader.StringCount = Header.StringCount + NewStringCount;
        NewHeader.MaterialCount = Count;
        NewHeader.MeshCount = Header.MeshCount;
        NewHeader.EntityCount = Header.EntityCount;
        NewHeader.LightCount = Header.LightCount;
        NewHeader.TriggerCount = Header.TriggerCount;
        NewHeader.SpawnCount = Header.SpawnCount;
        NewHeader.PropertyCount = Header.PropertyCount;
        NewHeader.StringTableOffset = sizeof(MapFileHeader);
        NewHeader.MaterialTableOffset = MapFormatAlign(NewHeader.StringTableOffset + StringBytes + NewStringBytes, 8);
        NewHeader.MeshTableOffset = NewHeader.MaterialTableOffset + (U64)Count * sizeof(MapFileMaterial);
        NewHeader.EntityTableOffset = NewHeader.MeshTableOffset + (U64)Header.MeshCount * sizeof(MapFileMesh);
        NewHeader.LightTableOffset = NewHeader.EntityTableOffset + (U64)Header.EntityCount * sizeof(MapFileEntity);
        NewHeader.TriggerTableOffset = NewHeader.LightTableOffset + (U64)Header.LightCount * sizeof(MapFileLight);
        NewHeader.SpawnTableOffset = NewHeader.TriggerTableOffset + (U64)Header.TriggerCount * sizeof(MapFileTrigger);
        NewHeader.PropertyTableOffset = NewHeader.SpawnTableOffset + (U64)Header.SpawnCount * sizeof(MapFileSpawn);
        NewHeader.BlobRegionOffset = MapFormatAlign(NewHeader.PropertyTableOffset + (U64)Header.PropertyCount * sizeof(MapFileProperty), 16);

        BlobBytes = (U64)FileSize - Header.BlobRegionOffset;
        BlobDelta = NewHeader.BlobRegionOffset - Header.BlobRegionOffset;
        BufferSize = (ISize)(NewHeader.BlobRegionOffset + BlobBytes);
        Buffer = (U8*)MemoryGp_Alloc(Gp, BufferSize, MemoryTagTemp);
        if (Buffer == NULL)
        {
                MapInternal_SetError("map buffer allocation failed");
                MemoryGp_Free(Gp, MaterialEntries);
                MemoryGp_Free(Gp, FileData);
                return false;
        }
        memset(Buffer, 0, (USize)BufferSize);

        // Header, the source string table verbatim, then the appended strings.
        memcpy(Buffer, &NewHeader, sizeof(NewHeader));
        Write = NewHeader.StringTableOffset;
        memcpy(Buffer + Write, (const U8*)FileData + Header.StringTableOffset, (USize)StringBytes);
        Write += StringBytes;
        for (I = 0; I < Count; ++I)
        {
                STR Fields[4];
                U32 Indices[4];
                U32 F;

                Fields[0] = Materials[I].Name ? Materials[I].Name : "";
                Fields[1] = Materials[I].Diffuse ? Materials[I].Diffuse : "";
                Fields[2] = Materials[I].Normal ? Materials[I].Normal : "";
                Fields[3] = Materials[I].RoughnessMetallic ? Materials[I].RoughnessMetallic : "";
                for (F = 0; F < 4; ++F)
                {
                        if (Fields[F][0] == '\0')
                        {
                                Indices[F] = EmptyIndex;
                        }
                        else
                        {
                                U32 Length = (U32)strlen(Fields[F]);

                                memcpy(Buffer + Write, &Length, sizeof(Length));
                                Write += sizeof(Length);
                                memcpy(Buffer + Write, Fields[F], Length);
                                Write += Length;
                                Indices[F] = AppendIndex;
                                ++AppendIndex;
                        }
                }
                memset(&MaterialEntries[I], 0, sizeof(MaterialEntries[I]));
                MaterialEntries[I].Name = Indices[0];
                MaterialEntries[I].Flags = Materials[I].Flags;
                MaterialEntries[I].Diffuse = Indices[1];
                MaterialEntries[I].Normal = Indices[2];
                MaterialEntries[I].RoughnessMetallic = Indices[3];
                MaterialEntries[I].BaseColor[0] = Materials[I].BaseColor[0];
                MaterialEntries[I].BaseColor[1] = Materials[I].BaseColor[1];
                MaterialEntries[I].BaseColor[2] = Materials[I].BaseColor[2];
                MaterialEntries[I].Roughness = Materials[I].Roughness;
                MaterialEntries[I].Metallic = Materials[I].Metallic;
                MaterialEntries[I].Alpha = Materials[I].Alpha;
        }
        {
                U32 Zero = 0;

                memcpy(Buffer + Write, &Zero, sizeof(Zero)); // the shared empty string
        }

        // Material table, then the untouched tables (the mesh entries get
        // their blob offsets rebased).
        Write = NewHeader.MaterialTableOffset;
        memcpy(Buffer + Write, MaterialEntries, (USize)Count * sizeof(MapFileMaterial));
        Write = NewHeader.MeshTableOffset;
        for (I = 0; I < Header.MeshCount; ++I)
        {
                MapFileMesh Entry;

                memcpy(&Entry, (const U8*)FileData + Header.MeshTableOffset + (U64)I * sizeof(MapFileMesh), sizeof(Entry));
                Entry.VertexOffset += BlobDelta;
                Entry.IndexOffset += BlobDelta;
                memcpy(Buffer + Write, &Entry, sizeof(Entry));
                Write += sizeof(Entry);
        }
        for (E = 0; E < Header.EntityCount; ++E)
        {
                memcpy(Buffer + Write, (const U8*)FileData + Header.EntityTableOffset + (U64)E * sizeof(MapFileEntity), sizeof(MapFileEntity));
                Write += sizeof(MapFileEntity);
        }
        for (E = 0; E < Header.LightCount; ++E)
        {
                memcpy(Buffer + Write, (const U8*)FileData + Header.LightTableOffset + (U64)E * sizeof(MapFileLight), sizeof(MapFileLight));
                Write += sizeof(MapFileLight);
        }
        for (E = 0; E < Header.TriggerCount; ++E)
        {
                memcpy(Buffer + Write, (const U8*)FileData + Header.TriggerTableOffset + (U64)E * sizeof(MapFileTrigger), sizeof(MapFileTrigger));
                Write += sizeof(MapFileTrigger);
        }
        for (E = 0; E < Header.SpawnCount; ++E)
        {
                memcpy(Buffer + Write, (const U8*)FileData + Header.SpawnTableOffset + (U64)E * sizeof(MapFileSpawn), sizeof(MapFileSpawn));
                Write += sizeof(MapFileSpawn);
        }
        for (E = 0; E < Header.PropertyCount; ++E)
        {
                memcpy(Buffer + Write, (const U8*)FileData + Header.PropertyTableOffset + (U64)E * sizeof(MapFileProperty), sizeof(MapFileProperty));
                Write += sizeof(MapFileProperty);
        }
        memcpy(Buffer + NewHeader.BlobRegionOffset, (const U8*)FileData + Header.BlobRegionOffset, (USize)BlobBytes);

        Result = FileSystem_WriteFileAtomic(DestinationPath, Buffer, BufferSize);
        MemoryGp_Free(Gp, Buffer);
        MemoryGp_Free(Gp, MaterialEntries);
        MemoryGp_Free(Gp, FileData);
        if (!Result)
        {
                MapInternal_SetError("writing '%s' failed", DestinationPath);
                return false;
        }
        return true;
}
