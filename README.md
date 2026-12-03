![alt text](https://github.com/pavelsdk/Game/blob/main/Resources/Branding/PNG/phosphor-engine-white.png "Game engine logo")

![Windows](https://img.shields.io/badge/Windows-0078D6?style=for-the-badge&logo=windows&logoColor=white)
![Vulkan API](https://img.shields.io/badge/Vulkan-%23AC162C.svg?style=for-the-badge&logo=vulkan&logoColor=white&logoSize=auto)
![C](https://img.shields.io/badge/c-%2300599C.svg?style=for-the-badge&logo=c&logoColor=white)

# Phosphor Game engine
Proprietary modular game engine developed with a focus on performance, scalability, and flexibility. Built around a fully modular architecture, it offers customizable systems, independent components, and a powerful foundation for advanced game development. Uses Clustered Deferred Renderer and PhosphorGI advanced software technology.

See LICENSE for more informations.

# Projects
- `Kernel` - the engine library: memory managers, containers, file system, settings, time, logging and crash logging, hashing, threading, job system, windowing, player input, Vulkan renderer, shaders, textures, materials, glTF content pipeline, scene system, PhosphorGI global illumination (the Gi module plus the GiTests clip math suite). No game code lives here.
- `GameLogic` - the game-oriented library on top of the Kernel: player, developer tools, world. Same modular architecture and coding rules as the Kernel.
- `Client` - the thin launcher: kernel module ladder, window, output, game loop.

Player-oriented settings (video, camera, renderer) live in `Bin\Settings\Settings.json` under the game root (the executable's directory): created with the code defaults on the first run (like the shader pipeline cache), editable by hand; a missing or malformed file falls back to the code defaults. Engine messages land in `Bin\Logs\Engine.log` (levels and categories, also printed to the console and the debugger). Player input is handled by the Kernel IO module: named actions with key binds plus the mouse grab mode for camera look.

# Development Workflow
There is no standalone map or game editor. Content is authored in Blender as modular kits (Bethesda-style: reusable kit pieces assembled into levels) and exported through glTF, the primary interchange format; a highly optimized proprietary binary format replaces glTF for shipping builds later.



Blender is the editor and the glTF it exports is what the engine runs, 1:1: the `Kernel/Gltf` module (on the vendored cgltf parser) loads scenes, geometry, materials and textures with the coordinates, units, object names and Principled BSDF slots exactly as the exporter wrote them (`+Y` up, meters, linear factors; see the mapping table in `Kernel/Materials/Materials.h`). `Kernel/Textures` is the content addressed texture store (identical images upload once, base color and emission decode sRGB while normal and metallic-roughness stay Non-Color) and `Kernel/Materials` holds the deduped material records, including the Mapping node's per-texture uv transforms (KHR_texture_transform: Offset / Rotation / Scale). The renderer shades the sun with four cascaded shadow maps - orthographic boxes fitted to the camera's frustum slices and snapped onto their own texel grid, percentage-closer filtered with a penumbra scaled by Blender's Sun Angle - and the shadow term is readable from compute, ready for PhosphorGI's surface cache relighting. The textured, double sided and alpha cutout G-buffer variants render it all in the deferred pipeline; alpha blended materials (Blender's Alpha Blend) render through the forward alpha pass after the deferred lights, sorted back to front and blended into the HDR target. The game itself is the editor: the developer tools are compiled into the executable when the `GAMELOGIC_DEV_TOOLS` preprocessor flag is set (the Debug configurations of `GameLogic.vcxproj` define it, the Release configurations) and run in-game - F1 toggles them, V toggles vsync, T toggles TAA, S toggles the sun shadow cascades, the stats line prints once a second while active. The `Kernel/Scenes` module is the scene system on that pipeline: the engine always loads the main scene - `main.gltf`, the Blender-authored main menu - at startup (asynchronously, from `Resources\GameAssets` under the game root), scenes switch asynchronously (a failed switch keeps the current one), and the scene's Blender camera, lights and sun drive the frame exactly as authored (the player's free-fly camera takes over when a scene has no camera). Menu and trigger logic lives in the glTF itself: a mesh object tagged with the `logic` custom property (or named `Logic_...`) becomes a clickable hotspot - the built-in `Quit` action exits the game, the built-in `LoadScene` action with the `scene` custom property loads that scene file, and any other name fires the code callback the game registered through `Scenes_RegisterLogic` (see `Kernel/Scenes/Scenes.h`). See `Kernel/ThirdParty/README.md` for the vendored library adoption plan of the content pipeline.

# Coding Rules
When interacting with, modifying, or extending the engine codebase, strictly follow these conventions:
- Allman Coding Style: Always use Allman brace style. Opening braces must be placed on a new line.
- PascalCase Naming: Use PascalCase consistently for all identifiers, including variables, functions, methods, classes, structs, enums, types, files, and directories.
- Compact Function Declarations: Keep function declarations and their arguments on a single line whenever reasonably possible. Do not split function parameters across multiple lines solely for visual formatting or alignment.
- Minimal Comments: Avoid unnecessary comments and excessive visual formatting. Do not add indentation, tabulation, alignment, or decorative spacing to make comments look visually structured. Comments should remain simple, concise, and directly above or beside the relevant code when necessary.
- Avoid Cosmetic Formatting: Do not introduce unnecessary line breaks, alignment, indentation tricks, or whitespace purely for aesthetic purposes. Prefer straightforward, compact, and consistent formatting.
- Respect Existing Code: Avoid unrelated refactoring or formatting changes. Preserve the existing implementation structure unless a change is necessary.
