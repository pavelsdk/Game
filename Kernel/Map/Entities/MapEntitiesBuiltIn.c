/*
        MapEntitiesBuiltIn.c - the engine built-in entity classes (lights,
        visibility control, skybox, player start) and the engine built-in
        materials (nodraw, sky, dev textures). Registered at Map_Initialize.
*/

#include "../MapInternal.h"

// Engine behavior of the built-in light classes: one dynamic light per
// instance. The instance properties are final here (class defaults merged
// with the placed values), so the values are read directly.

static void MapBuiltInLightSpawn(void* UserData, Map* MapData, MapEntityInstance* Instance)
{
        RendererLight Light;
        STR Text;

        MAP_UNUSED(UserData);
        memset(&Light, 0, sizeof(Light));
        Light.Color[0] = 1.0f;
        Light.Color[1] = 1.0f;
        Light.Color[2] = 1.0f;
        Light.Intensity = 8.0f;
        Light.Radius = 10.0f;
        memcpy(Light.Position, Instance->Position, sizeof(Light.Position));
        if (MapEntity_FindProperty(Instance, MAP_KEY_COLOR, &Text))
        {
                MapInternal_ParseVector3(Text, Light.Color);
        }
        if (MapEntity_FindProperty(Instance, MAP_KEY_INTENSITY, &Text))
        {
                Light.Intensity = (F32)strtod(Text, NULL);
        }
        if (MapEntity_FindProperty(Instance, MAP_KEY_RADIUS, &Text))
        {
                Light.Radius = (F32)strtod(Text, NULL);
        }
        if (Light.Radius <= 0.0f)
        {
                Light.Radius = 10.0f;
        }
        Instance->Light = Map_AddLight(MapData, &Light);
}

static void MapBuiltInLightDestroy(void* UserData, Map* MapData, MapEntityInstance* Instance)
{
        MAP_UNUSED(UserData);
        if (Instance->Light != MAP_ENTITY_NO_LIGHT)
        {
                Map_RemoveLight(MapData, Instance->Light);
                Instance->Light = MAP_ENTITY_NO_LIGHT;
        }
}

// Engine behavior of func_visibility: hide or show one render group (the
// "group" property of map entities) when the instance spawns.

static Bool MapBuiltInTruthy(STR Text)
{
        return Text != NULL && (strcmp(Text, "1") == 0 || strcmp(Text, "true") == 0 || strcmp(Text, "yes") == 0);
}

static void MapBuiltInVisibilitySpawn(void* UserData, Map* MapData, MapEntityInstance* Instance)
{
        STR Group = NULL;
        STR StartHidden = NULL;

        MAP_UNUSED(UserData);
        if (!MapEntity_FindProperty(Instance, MAP_KEY_GROUP, &Group) || Group == NULL || Group[0] == '\0')
        {
                return;
        }
        MapEntity_FindProperty(Instance, MAP_KEY_START_HIDDEN, &StartHidden);
        Map_SetGroupVisible(MapData, Group, !MapBuiltInTruthy(StartHidden));
}

// The registry

void MapEntities_RegisterBuiltIns()
{
        MapEntityClassTemplate Template;
        MapEntityPropertySpec Properties[6];

        memset(&Template, 0, sizeof(Template));
        memset(Properties, 0, sizeof(Properties));

        Template.Category = MapEntityCategoryLight;
        Template.Flags = MAP_ENTITY_CLASS_POINT;
        Properties[0].Key = MAP_KEY_COLOR;
        Properties[0].Value = "1 1 1";
        Properties[0].Description = "linear RGB";
        Properties[1].Key = MAP_KEY_INTENSITY;
        Properties[1].Value = "8";
        Properties[1].Description = "brightness multiplier";
        Properties[2].Key = MAP_KEY_RADIUS;
        Properties[2].Value = "10";
        Properties[2].Description = "reach in world units";
        Template.Name = MAP_ENTITY_CLASS_LIGHT_POINT;
        Template.Description = "point light: one dynamic light per instance";
        Template.Editor.Color[0] = 1.0f;
        Template.Editor.Color[1] = 0.9f;
        Template.Editor.Color[2] = 0.6f;
        Template.Editor.Size = 16.0f;
        Template.Properties = Properties;
        Template.PropertyCount = 3;
        Template.Spawn = MapBuiltInLightSpawn;
        Template.Destroy = MapBuiltInLightDestroy;
        MapEntities_RegisterClass(&Template);

        Properties[0].Description = "linear RGB";
        Properties[3].Key = MAP_KEY_INNER_ANGLE;
        Properties[3].Value = "30";
        Properties[3].Description = "cone inner angle in degrees";
        Properties[4].Key = MAP_KEY_OUTER_ANGLE;
        Properties[4].Value = "45";
        Properties[4].Description = "cone outer angle in degrees";
        Properties[5].Key = MAP_KEY_ANGLES;
        Properties[5].Value = "0 0 0";
        Properties[5].Description = "pitch yaw roll in degrees";
        Template.Name = MAP_ENTITY_CLASS_LIGHT_SPOT;
        Template.Base = MAP_ENTITY_CLASS_LIGHT_POINT;
        Template.Description = "spot light: rendered as its point light until the renderer grows cone support";
        Template.Editor.Color[0] = 1.0f;
        Template.Editor.Color[1] = 0.7f;
        Template.Editor.Color[2] = 0.3f;
        Template.PropertyCount = 6;
        MapEntities_RegisterClass(&Template);

        memset(Properties, 0, sizeof(Properties));
        Properties[0].Key = MAP_KEY_ANGLES;
        Properties[0].Value = "0 0 0";
        Properties[0].Description = "pitch yaw roll in degrees";
        Properties[1].Key = MAP_KEY_COLOR;
        Properties[1].Value = "1 0.95 0.85";
        Properties[1].Description = "linear RGB";
        Properties[2].Key = MAP_KEY_INTENSITY;
        Properties[2].Value = "3";
        Properties[2].Description = "brightness multiplier";
        Template.Name = MAP_ENTITY_CLASS_LIGHT_ENVIRONMENT;
        Template.Base = NULL;
        Template.Description = "sun and ambient look; the game reads the values into RendererEnvironment";
        Template.Editor.Color[0] = 1.0f;
        Template.Editor.Color[1] = 0.95f;
        Template.Editor.Color[2] = 0.85f;
        Template.Editor.Size = 24.0f;
        Template.Spawn = NULL;
        Template.Destroy = NULL;
        Template.PropertyCount = 3;
        MapEntities_RegisterClass(&Template);

        memset(Properties, 0, sizeof(Properties));
        Properties[0].Key = MAP_KEY_SKYNAME;
        Properties[0].Value = "sky_day01";
        Properties[0].Description = "skybox material name";
        Properties[1].Key = "angles";
        Properties[1].Value = "0 0 0";
        Properties[1].Description = "pitch yaw roll in degrees";
        Template.Category = MapEntityCategoryEnvironment;
        Template.Name = MAP_ENTITY_CLASS_SKYBOX;
        Template.Description = "the map skybox; data only until the renderer draws one";
        Template.Editor.Color[0] = 0.35f;
        Template.Editor.Color[1] = 0.55f;
        Template.Editor.Color[2] = 0.9f;
        Template.Editor.Size = 32.0f;
        Template.PropertyCount = 2;
        MapEntities_RegisterClass(&Template);

        memset(Properties, 0, sizeof(Properties));
        Properties[0].Key = MAP_KEY_YAW;
        Properties[0].Value = "0";
        Properties[0].Description = "facing in radians";
        Properties[1].Key = "team";
        Properties[1].Value = "0";
        Properties[1].Description = "game defined team filter";
        Template.Category = MapEntityCategoryPlayer;
        Template.Name = MAP_ENTITY_CLASS_PLAYER_START;
        Template.Description = "player spawn point (compiled into the spawn table by the editor)";
        Template.Editor.Color[0] = 0.3f;
        Template.Editor.Color[1] = 1.0f;
        Template.Editor.Color[2] = 0.3f;
        Template.Editor.Size = 24.0f;
        Template.PropertyCount = 2;
        MapEntities_RegisterClass(&Template);

        memset(Properties, 0, sizeof(Properties));
        Properties[0].Key = MAP_KEY_GROUP;
        Properties[0].Value = "default";
        Properties[0].Description = "render group this volume controls";
        Properties[1].Key = MAP_KEY_START_HIDDEN;
        Properties[1].Value = "0";
        Properties[1].Description = "1 hides the group when the map loads";
        Template.Category = MapEntityCategoryGeometry;
        Template.Flags = MAP_ENTITY_CLASS_BRUSH;
        Template.Name = MAP_ENTITY_CLASS_VISIBILITY;
        Template.Description = "hides or shows the render group of the map geometry inside its volume";
        Template.Editor.Color[0] = 0.8f;
        Template.Editor.Color[1] = 0.4f;
        Template.Editor.Color[2] = 1.0f;
        Template.Editor.Size = 16.0f;
        Template.Spawn = MapBuiltInVisibilitySpawn;
        Template.PropertyCount = 2;
        MapEntities_RegisterClass(&Template);
}

// Engine built-in materials

typedef struct MapBuiltInMaterialEntry
{
        STR Name;
        MapMaterialDefinition Definition;
} MapBuiltInMaterialEntry;

static const MapBuiltInMaterialEntry MapBuiltInMaterials[] =
{
        { MAP_BUILTIN_MATERIAL_NODRAW, { MAP_BUILTIN_MATERIAL_NODRAW, { 0.02f, 0.02f, 0.02f }, 1.0f, 0.0f, 0.0f, MAP_MATERIAL_FLAG_NODRAW, "", "", "" } },
        { "engine/sky", { "engine/sky", { 0.04f, 0.07f, 0.12f }, 1.0f, 0.0f, 0.0f, 0, "", "", "" } },
        { "engine/dev/white", { "engine/dev/white", { 0.9f, 0.9f, 0.9f }, 0.6f, 0.0f, 0.0f, 0, "", "", "" } },
        { "engine/dev/grey", { "engine/dev/grey", { 0.5f, 0.5f, 0.5f }, 0.6f, 0.0f, 0.0f, 0, "", "", "" } },
        { "engine/dev/black", { "engine/dev/black", { 0.1f, 0.1f, 0.1f }, 0.6f, 0.0f, 0.0f, 0, "", "", "" } },
        { "engine/dev/orange", { "engine/dev/orange", { 1.0f, 0.5f, 0.1f }, 0.6f, 0.0f, 0.0f, 0, "", "", "" } },
        { "engine/dev/measure", { "engine/dev/measure", { 0.6f, 0.6f, 0.6f }, 0.8f, 0.0f, 0.0f, 0, "", "", "" } },
        { "engine/metal", { "engine/metal", { 0.75f, 0.75f, 0.78f }, 0.25f, 1.0f, 0.0f, 0, "", "", "" } }
};

U32 Map_GetBuiltInMaterialCount()
{
        return (U32)MAP_ARRAY_COUNT(MapBuiltInMaterials);
}

Bool Map_GetBuiltInMaterial(U32 Index, MapMaterialDefinition* Out)
{
        if (Out == NULL || Index >= (U32)MAP_ARRAY_COUNT(MapBuiltInMaterials))
        {
                return false;
        }
        *Out = MapBuiltInMaterials[Index].Definition;
        return true;
}

Bool Map_FindBuiltInMaterial(STR Name, MapMaterialDefinition* Out)
{
        U32 I;

        if (Name == NULL)
        {
                return false;
        }
        for (I = 0; I < (U32)MAP_ARRAY_COUNT(MapBuiltInMaterials); ++I)
        {
                if (strcmp(MapBuiltInMaterials[I].Name, Name) == 0)
                {
                        return Map_GetBuiltInMaterial(I, Out);
                }
        }
        return false;
}
