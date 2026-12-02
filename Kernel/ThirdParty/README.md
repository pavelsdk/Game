# ThirdParty

Vendored header-only (Miniz: single translation unit) libraries used by the Kernel. Each folder contains the upstream headers and its license file. File names are kept as-is for easy upstream updates.

## Stb

Single-file public-domain libraries by Sean Barrett and contributors (dual licensed public domain / MIT, see `Stb/LICENSE`).

| Header | Version | Purpose |
| --- | --- | --- |
| `stb_truetype.h` | v1.28 | TTF/OTF font loading, glyph rasterization, UTF-8 codepoint iteration. The core of text rendering. |
| `stb_rect_pack.h` | v1.02 | Rectangle packing, used to build font glyph atlases and texture atlases. |
| `stb_image.h` | v2.34 | Image loading: PNG, JPEG, TGA, BMP, PSD, GIF, HDR, PIC. |
| `stb_image_write.h` | v1.19 | Image writing: PNG, JPG, TGA, BMP, HDR. |
| `stb_image_resize2.h` | v2.51 | High-quality image resizing with filters. Separate repo license in `Stb/LICENSE_STB_IMAGE_RESIZE`. |
| `stb_ds.h` | v0.98 | Dynamic arrays, hash maps and string maps. |
| `stb_sprintf.h` | v1.10 | Fast, portable `sprintf`/`snprintf` replacement. Separate repo license in `Stb/LICENSE_STB_SPRINTF`. |

Usage: include the header wherever you need the declarations, and define the implementation macro in exactly one translation unit before including it:

```c
#define STB_TRUETYPE_IMPLEMENTATION
#include "ThirdParty/Stb/stb_truetype.h"
```

Note: `stbtt_PackFontRange` and friends already use an embedded copy of the rect packer. Do not define both `STB_TRUETYPE_IMPLEMENTATION` and `STB_RECT_PACK_IMPLEMENTATION` in the same translation unit; use `stb_rect_pack.h` on its own for custom atlas packing.

## Json

`json.h` (sheredom) — single-header JSON parser/encoder. In use by `Kernel/Settings/Settings.c` (`JSON_IMPLEMENTATION`, parse-tree allocation backed by the module's gp); also the JSON side of the future glTF content pipeline. Unlicense (public domain), see `Json/LICENSE`.

```c
#define JSON_IMPLEMENTATION
#include "ThirdParty/Json/json.h"
```

## Cgltf

`cgltf.h` (jkuhlmann, v1.14) — single-file glTF 2.0 / GLB parser written in C99: the whole scene graph (nodes, meshes, accessors, buffer views), materials, PBR parameters and the common `KHR_*` material extensions as plain structs. No image decoding, no upload, no dependency - the Kernel's `Textures` module owns image decoding and the renderer owns the GPU side, so the parser stays the parser. MIT, see `Cgltf/LICENSE`.

```c
#define CGLTF_IMPLEMENTATION
#include "ThirdParty/Cgltf/cgltf.h"
```

The implementation lives in `Kernel/Gltf/Gltf.c` (exactly one translation unit). The module routes cgltf's allocations through the engine memory module via the `cgltf_options` memory callbacks, so parse trees join the leak report.

## Utf8

`utf8.h` (sheredom) — single-header UTF-8 string library (codepoint iteration, case conversion, validation). Useful together with `stb_truetype.h` when rendering text. Unlicense (public domain), see `Utf8/LICENSE`.

```c
#define UTF8_IMPLEMENTATION
#include "ThirdParty/Utf8/utf8.h"
```

## Utest

`utest.h` (sheredom) — single-header unit testing framework for testing Kernel modules. Unlicense (public domain), see `Utest/LICENSE`.

```c
#define UTEST_IMPLEMENTATION
#include "ThirdParty/Utest/utest.h"
```

## Cglm

`cglm/` (recp) — header-only 3D math library: vec2/3/4, ivec, mat2/3/4 and non-square matrices, quaternions, affine transforms, frustum/AABB/sphere/ray, camera (perspective/ortho, lookat), project/unproject, easing and curves. All functions are `static inline`, so there is no implementation macro and no translation unit to compile. MIT, see `Cglm/LICENSE`.

```c
#include "ThirdParty/Cglm/cglm/cglm.h"

mat4 Model;
glm_mat4_identity(Model);
glm_translate(Model, (vec3){ 1.0f, 2.0f, 3.0f });
```

Column-major, right-handed by default; `cglm/common.h` lists the optional config macros (for example `CGLM_FORCE_DEPTH_ZERO_TO_ONE` and `CGLM_FORCE_LEFT_HANDED` for the projection helpers). The vendored tree keeps the upstream `cglm/` directory so upstream diffs stay trivial.

## Miniz

`miniz.h` + `miniz.c` (richgel999, release 3.0.2) — lossless compression and archive library in one translation unit: zlib-style deflate/inflate (a drop-in for the most used zlib APIs), PNG writing and a complete ZIP reader/writer/appender. MIT, see `Miniz/LICENSE`.

Unlike the pure header-only libraries above, miniz is compiled once: `Kernel.vcxproj` already contains the `ThirdParty\Miniz\miniz.c` translation unit, so you only include the header:

```c
#include "ThirdParty/Miniz/miniz.h"
```

The pair is the official release amalgamation (not the split repo sources). Trim it with the `MINIZ_NO_*` defines documented in `miniz.h` (for example `MINIZ_NO_ARCHIVE_APIS`, `MINIZ_NO_STDIO`) if only the codec is needed.

## Xxhash

`xxhash.h` (Cyan4973, v0.8.2) — extremely fast non-cryptographic hash (XXH32/XXH64/XXH3_64/XXH3_128) for asset hashing, cache keys and checksums. BSD 2-Clause, see `Xxhash/LICENSE`.

The Kernel adopts it through `Kernel/Hash` (`Hash_String32` / `Hash_String64` / `Hash_Data64` / `Hash_Combine64`),
compiled with `XXH_INLINE_ALL` in `Hash.c`. Two integration styles otherwise, pick one per program:

```c
#define XXH_IMPLEMENTATION /* plus XXH_STATIC_LINKING_ONLY for the unstable APIs */
#include "ThirdParty/Xxhash/xxhash.h" // implementation in exactly one translation unit
```

or fully header-only by including it everywhere with:

```c
#define XXH_INLINE_ALL
#include "ThirdParty/Xxhash/xxhash.h"
```

## Libdivide

`libdivide.h` (ridiculousfish, v5.4.0) — optimized integer division: precompute a divisor once (`struct libdivide_s32`/`u32`/`s64`/`u64`), then divide many values with multiplications and shifts instead of the hardware divider. Useful in hot loops (spatial hashing, bucketing, cluster indexing). zlib license, see `Libdivide/LICENSE.txt`.

```c
#include "ThirdParty/Libdivide/libdivide.h"

struct libdivide_u32_t Divider = libdivide_u32_gen(64);
U32 Index = libdivide_u32_do(ClusterId, &Divider); // compiles to multiply + shift
```

Self-contained; the optional `constant_fast_div.h` and its generated 16-bit tables (about 6 MB) were not vendored — grab them from upstream if constant 16-bit divisors are ever needed.

## Adoption plan

`Json` is vendored and adopted by the Settings module; `Xxhash` is vendored and adopted by the Hash module;
`Cgltf` is vendored and adopted by the Gltf module; `Stb/stb_image.h` is vendored and adopted by the Textures module;
`Miniz` is vendored and compiled but not yet referenced. Everything else below is vendored but intentionally not yet included by any Kernel or GameLogic source file; each library is adopted when its workstream lands, not before (an unused seam today is a bug surface tomorrow). The plan, by trigger:

- glTF content pipeline (Blender modular kits, `.gltf` / `.glb`): landed. `Cgltf/cgltf.h` parses the scene graph and material blocks (`Kernel/Gltf`), `Stb/stb_image.h` decodes the textures (`Kernel/Textures`), `Miniz` still waits for the archive side of asset packs.
- Optimized binary format: `Hash` for content-hash cache keys and chunk checksums (through `Hash_Data64Seeded`), `Miniz` deflate for optional chunk compression.
- In-game developer tools (text overlays): `Stb/stb_truetype.h` and `Stb/stb_rect_pack.h` for glyph atlases, `Utf8/utf8.h` for codepoint iteration, later `Stb/stb_image_write.h` for screenshot and debug-dump features.
- GameLogic scene code (once world transforms land): `Cglm` with `CGLM_FORCE_DEPTH_ZERO_TO_ONE`; the Kernel's hand-rolled `Utils/Math.h` stays as is - it encodes the Vulkan y-down / 0..1 depth conventions directly and is tested hot-path code, so swapping it for a vendored equivalent is not a clear gain.
- Kernel unit tests: `Utest/utest.h` (and a `Tests` project in the solution).
- Revisited later, no trigger yet: `Stb/stb_sprintf.h` (all formatting is Windows CRT `snprintf` on cold diagnostic paths), `Stb/stb_image_resize2.h`, `Libdivide/libdivide.h` (no hot non-constant integer division exists; the cluster tile math is compile-time constants). `Stb/stb_ds.h` stays vendored but will not be adopted: it reallocates internally, which bypasses the memory module's leak tracking; the hand-rolled `Kernel/Containers` (typed array, U64 key map, generational handle pool on the gp allocators) owns that role instead.
