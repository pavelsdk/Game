# ThirdParty

Vendored header-only libraries used by the Kernel. Each folder contains the upstream headers and its license file. File names are kept as-is for easy upstream updates.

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

`json.h` (sheredom) — single-header JSON parser/encoder for configuration files and data interchange. Unlicense (public domain), see `Json/LICENSE`.

```c
#define JSON_IMPLEMENTATION
#include "ThirdParty/Json/json.h"
```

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
