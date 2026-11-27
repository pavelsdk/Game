![alt text](https://github.com/pavelsdk/Game/blob/main/Resources/Branding/PNG/phosphor-engine-white.png "Game engine logo")

![Windows](https://img.shields.io/badge/Windows-0078D6?style=for-the-badge&logo=windows&logoColor=white)
![Vulkan API](https://img.shields.io/badge/Vulkan-%23AC162C.svg?style=for-the-badge&logo=vulkan&logoColor=white&logoSize=auto)
![C](https://img.shields.io/badge/c-%2300599C.svg?style=for-the-badge&logo=c&logoColor=white)

# Phosphor Game engine
Proprietary modular game engine developed with a focus on performance, scalability, and flexibility. Built around a fully modular architecture, it offers customizable systems, independent components, and a powerful foundation for advanced game development. Uses Clustered Deferred Renderer and PhosphorGI advanced software technology.

See LICENSE for more informations.

# Applications
- **Client** - the runtime viewer: loads a map or glTF scene (`.pmap`, `.gltf`, `.glb`) through the asset module and renders it with the clustered deferred renderer (`Client <asset path>`).
- **Editor** - the authoring tool: asset browser, material editor, world outliner and a 3D preview viewport over the same kernel modules. Creates and manages the engine formats (maps, materials) and saves `.pmap` files through the map builder.

# Coding Rules
When interacting with, modifying, or extending the engine codebase, strictly follow these conventions:
- Allman Coding Style: Always use Allman brace style. Opening braces must be placed on a new line.
- PascalCase Naming: Use PascalCase consistently for all identifiers, including variables, functions, methods, classes, structs, enums, types, files, and directories.
- Compact Function Declarations: Keep function declarations and their arguments on a single line whenever reasonably possible. Do not split function parameters across multiple lines solely for visual formatting or alignment.
- Minimal Comments: Avoid unnecessary comments and excessive visual formatting. Do not add indentation, tabulation, alignment, or decorative spacing to make comments look visually structured. Comments should remain simple, concise, and directly above or beside the relevant code when necessary.
- Avoid Cosmetic Formatting: Do not introduce unnecessary line breaks, alignment, indentation tricks, or whitespace purely for aesthetic purposes. Prefer straightforward, compact, and consistent formatting.
- Respect Existing Code: Avoid unrelated refactoring or formatting changes. Preserve the existing implementation structure unless a change is necessary.
