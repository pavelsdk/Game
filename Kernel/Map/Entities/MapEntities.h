#pragma once

/*
        Map Entity Classes - modular entity templates (Source style) loaded
        from JSON and registered from code, plus the runtime instances.

        Rules
        ================================================================================
        - The registry lives inside the map module: Map_Initialize registers
                        the engine built-in classes (lights, visibility control, player
                        start, skybox), game code may register more with
                        MapEntities_RegisterClass, and JSON template files add or extend
                        classes with MapEntities_LoadTemplates (needs the file system
                        module). Register and load templates from the main thread,
                        before maps are loaded.
        - A class is data plus optional engine behavior: Spawn / Destroy
                        callbacks the module fires when an instance of the class is
                        created on or removed from a map (Map_CreateEntity, the load
                        pass). Classes derive from each other with Base: the child
                        inherits the category, flags, editor look, callbacks and
                        property defaults it does not set itself, its properties
                        override the base ones by key (JSON templates subclass the
                        built-ins the same way).
        - Every map entity may carry a "classname" property. The load pass
                        (MapJob_Finalize / Map_Load, main thread) turns each entity with
                        a known classname into an instance of that class: the class
                        defaults merged with the entity's own properties. Unknown
                        classnames stay plain map data the game can still read through
                        the property accessors.
        - Engine behavior of the built-ins: light classes add a dynamic light
                        to the map (Map_AddLight, the game feeds the merged list to
                        RendererOutput_BeginFrame or calls Map_CollectLights), the
                        visibility class hides or shows a render group (the "group"
                        property of map entities, Map_SetGroupVisible), and the nodraw
                        material (Map_GetBuiltInMaterial) draws nothing while staying
                        solid for the queries and the ray cast. Classes without engine
                        behavior (skybox, player start) are pure data the game
                        interprets.
        - Instances and dynamic lights belong to one map; destroying the map
                        destroys them (Destroy callbacks fire). Runtime property changes
                        (MapEntity_SetProperty) do not re-run engine behavior; destroy
                        and re-create the instance instead.
        - Failures never crash the process: functions return NULL / false / 0.
                        The module is silent; the reason of the last failure is available
                        from Map_GetLastError().

        Notes
        ================================================================================
        - JSON templates: one object per class, or an array of them, in a
                        .json file. Schema (every field optional except "class"):
                        { "class": "light_torch", "base": "light_point",
                          "category": "light" (light | geometry | player |
                                          environment | logic),
                          "description": "a flickering torch",
                          "flags": ["point"] (point | brush | mesh),
                          "editor": { "color": [1.0, 0.6, 0.2], "size": 12, "hidden": false },
                          "properties": { "intensity": "12",
                                          "color": { "value": "1 0.7 0.4", "description": "linear RGB" } } }
                        Property values are strings (the Source key/value convention);
                        numbers are formatted by the author. LoadTemplates accepts one
                        file or a directory (every *.json inside, non-recursive) and
                        registers the classes of every file it could parse.
        - The JSON parser is the vendored header-only json.h
                        (Kernel\ThirdParty\Json); its transient DOM is malloc'ed and
                        freed inside MapEntities_LoadTemplates, the classes themselves
                        live in the module allocator.
        - The future editor: read the registry for the entity palette
                        (category, editor look, property defaults), place instances from
                        the JSON template, then serialize them with
                        MapBuilder_AddClassEntity (light classes compile into the light
                        table, player start classes into the spawn table, everything
                        else becomes a map entity carrying "classname" and the merged
                        properties).
        - Class name strings are compared case-sensitively, property keys too
                        (the Source engine lowercases; keep the convention in the data).

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Map\Entities\MapEntities*.c);
                        include Map.h for the map API and Entities\MapEntities.h for the
                        entity classes (it includes Map.h itself), then link Kernel.lib /
                        import Kernel.dll.
*/

#include "../Map.h"

// Longest class, property key or group name the registry copies.
#define MAP_ENTITY_NAME 64

// Sentinels MAP_ENTITY_NO_ENTITY / MAP_ENTITY_NO_LIGHT live in Map.h.

// Palette category of a class (editor grouping plus engine hints).
typedef enum MapEntityCategory
{
        MapEntityCategoryNone = 0,
        MapEntityCategoryLight, // feeds the renderer lights through Map_AddLight
        MapEntityCategoryGeometry, // controls rendering of map geometry
        MapEntityCategoryPlayer, // spawn points
        MapEntityCategoryEnvironment, // skybox and environment look
        MapEntityCategoryLogic // game logic, no engine behavior
} MapEntityCategory;

// Placement flags of a class (how the editor places it in the world).
#define MAP_ENTITY_CLASS_POINT (1u << 0) // placed by origin (light, spawn)
#define MAP_ENTITY_CLASS_BRUSH (1u << 1) // placed with volume bounds (func_*)
#define MAP_ENTITY_CLASS_MESH (1u << 2) // placed on instanced map geometry

// Well-known built-in class names (registered at Map_Initialize).
#define MAP_ENTITY_CLASS_LIGHT_POINT "light_point"
#define MAP_ENTITY_CLASS_LIGHT_SPOT "light_spot"
#define MAP_ENTITY_CLASS_LIGHT_ENVIRONMENT "light_environment"
#define MAP_ENTITY_CLASS_VISIBILITY "func_visibility"
#define MAP_ENTITY_CLASS_SKYBOX "skybox"
#define MAP_ENTITY_CLASS_PLAYER_START "player_start"

// The engine built-in nodraw material: meshes using it never render but stay
// solid for the box queries and the ray cast (the Source NODRAW). Meshes of
// a material carrying MAP_MATERIAL_FLAG_NODRAW (Map.h) behave the same
// without depending on the material name.
#define MAP_BUILTIN_MATERIAL_NODRAW "engine/nodraw"

/* Property keys the built-in classes read (any other key is game data).
* They follow the Source convention: lowercase, compared case-sensitively. */
#define MAP_KEY_COLOR "color" // "r g b", linear
#define MAP_KEY_INTENSITY "intensity" // brightness multiplier
#define MAP_KEY_RADIUS "radius" // light reach in world units
#define MAP_KEY_INNER_ANGLE "inner_angle" // spot cone inner angle, degrees
#define MAP_KEY_OUTER_ANGLE "outer_angle" // spot cone outer angle, degrees
#define MAP_KEY_ANGLES "angles" // "pitch yaw roll", degrees
#define MAP_KEY_YAW "yaw" // radians around the world up axis
#define MAP_KEY_SKYNAME "skyname" // skybox material name
#define MAP_KEY_START_HIDDEN "start_hidden" // 1 hides the group at load

typedef struct MapEntityInstance MapEntityInstance;

/* Fired when an instance of the class was created on MapData (all properties
* are final) respectively when it is about to be removed. The instance is
* valid inside the callback and dead right after the Destroy return. */
typedef void (*MapEntitySpawnFn)(void* UserData, Map* MapData, MapEntityInstance* Instance);
typedef void (*MapEntityDestroyFn)(void* UserData, Map* MapData, MapEntityInstance* Instance);

// One default property of a class (Source style key/value).
typedef struct MapEntityPropertySpec
{
        STR Key; // required, copied
        STR Value; // default value, copied, "" when NULL
        STR Description; // optional editor tooltip, copied, "" when NULL
} MapEntityPropertySpec;

// Editor look of a class (what the future map editor draws).
typedef struct MapEntityEditorSpec
{
        F32 Color[3]; // linear wireframe color, black uses the category default
        F32 Size; // gizmo size in world units, 0 uses the category default
        Bool Hidden; // class exists but is not offered in the palette
} MapEntityEditorSpec;

// Class registration input (code side; JSON fills the same fields).
typedef struct MapEntityClassTemplate
{
        STR Name; // required, e.g. "light_point"
        STR Base; // optional base class name, merged before the own fields
        MapEntityCategory Category; // None -> inherit from Base
        U32 Flags; // MAP_ENTITY_CLASS_* , 0 -> inherit from Base
        STR Description; // optional, copied
        MapEntityEditorSpec Editor; // zero color / size -> inherit from Base
        const MapEntityPropertySpec* Properties; // optional, PropertyCount entries, copied
        U32 PropertyCount;
        MapEntitySpawnFn Spawn; // optional, NULL -> inherit from Base
        MapEntityDestroyFn Destroy; // optional, NULL -> inherit from Base
        void* UserData; // passed to the callbacks, not copied
} MapEntityClassTemplate;

// Class as the registry reports it. The strings are engine strings, valid
// until the class is re-registered or the module shuts down.
typedef struct MapEntityClassInfo
{
        STR Name;
        STR Base; // "" when the class has none
        MapEntityCategory Category;
        U32 Flags;
        STR Description;
        MapEntityEditorSpec Editor;
        U32 PropertyCount; // read them with MapEntities_GetClassProperty
        STR Source; // template file the class came from, "" when code-registered
} MapEntityClassInfo;

/* Register one class (a copy is stored). Re-registering a name replaces the
* class in place and keeps every instance index stable. Returns false for a
* NULL template, a missing name, an unknown base or an allocation failure. */
Bool MapEntities_RegisterClass(const MapEntityClassTemplate* Template);

/* True when a class with that name is registered. */
Bool MapEntities_ClassExists(STR Name);

U32 MapEntities_GetClassCount();

/* Iterate the registry (palette order: built-ins first, then registration
* and template load order). */
Bool MapEntities_GetClass(U32 Index, MapEntityClassInfo* Out);

Bool MapEntities_FindClass(STR Name, MapEntityClassInfo* Out); // NULL-safe, case-sensitive

/* Property defaults of a class. Out receives engine strings valid like the
* class info; Description is "" when the class did not set one. */
Bool MapEntities_GetClassProperty(STR ClassName, U32 Index, MapEntityPropertySpec* Out);

/* First key match of a class (base defaults merged in). */
Bool MapEntities_FindClassProperty(STR ClassName, STR Key, STR* ValueOut);

/* Merge the class defaults with overrides into Out (defaults first, override
* values replace by key, new keys append). Returns false and leaves CountOut
* untouched when the class is unknown or Cap is too small. */
Bool MapEntities_CompileProperties(STR ClassName, const MapPropertyDefinition* Overrides, U32 OverrideCount, MapPropertyDefinition* Out, U32 Cap, U32* CountOut);

/* Parse one .json file (one object or an array of them) or every *.json in
* one directory (non-recursive) into registered classes. CountOut (optional)
* receives how many classes were registered. A malformed file fails the call
* (the reason lands in Map_GetLastError); classes of earlier files stay. */
Bool MapEntities_LoadTemplates(STR Path, U32* CountOut);

/* Compile the light of a light class (built-in defaults plus overrides) at
* Position: "color" ("r g b", linear), "intensity", "radius". Returns false
* when the class is unknown or not a light. */
Bool MapEntities_CompileLight(STR ClassName, const MapPropertyDefinition* Overrides, U32 OverrideCount, const F32 Position[3], RendererLight* Out);

// Instances (entities of a class living on one map)

/* Instances store only the properties that differ from their class defaults
* (the Source override model): lookups fall back to the class default when
* the instance carries no value of its own, and setting a property back to
* the class default removes the override again. */
MapEntityInstance* Map_CreateEntity(Map* MapData, STR ClassName, STR Name, const F32 Position[3], const MapPropertyDefinition* Properties, U32 PropertyCount);

/* Remove one instance (its Destroy behavior fires, its light goes away).
* NULL-safe. */
void Map_DestroyEntity(Map* MapData, MapEntityInstance* Instance);

/* Remove every instance of the map (load-created and runtime ones). */
void Map_DestroyEntities(Map* MapData);

U32 Map_GetInstanceCount(const Map* MapData); // live instances

/* Slots (live plus destroyed-not-reused). The slot index is the stable
* instance handle: Map_GetInstance(Slot) returns NULL once that instance
* was destroyed, a pointer to it otherwise. */
U32 Map_GetInstanceSlotCount(const Map* MapData);

/* Instance by slot. Destroying one instance never moves or invalidates the
* others (the storage is chunked, slots are reused from a free list); the
* pointer dies with its own instance or the map. NULL for a dead or out of
* range slot. */
MapEntityInstance* Map_GetInstance(const Map* MapData, U32 Slot);

// Instance as the engine sees it. Strings are engine strings, valid until
// the instance is destroyed.
typedef struct MapEntityInstanceInfo
{
        STR ClassName;
        STR Name; // "" when the instance has none
        MapEntityCategory Category;
        U32 Flags;
        F32 Position[3]; // world space origin
        U32 PropertyCount;
        U32 Entity; // owning map entity index, MAP_ENTITY_NO_ENTITY when runtime-created
} MapEntityInstanceInfo;

Bool MapEntity_GetInfo(const MapEntityInstance* Instance, MapEntityInstanceInfo* Out);

U32 MapEntity_GetPropertyCount(const MapEntityInstance* Instance);

/* Key/value pair by index (class defaults with the instance overrides
* applied, then the overrides the class does not know). */
Bool MapEntity_GetProperty(const MapEntityInstance* Instance, U32 Index, STR* Key, STR* Value);

/* First key match of the instance (its own value, else the class default). */
Bool MapEntity_FindProperty(const MapEntityInstance* Instance, STR Key, STR* Value);

/* Set or add one override at runtime (copied; setting a class property back
* to its default removes the override again). Engine behavior is not re-run;
* destroy and re-create the instance to apply it. */
Bool MapEntity_SetProperty(MapEntityInstance* Instance, STR Key, STR Value);
