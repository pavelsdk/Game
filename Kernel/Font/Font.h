#pragma once

/*
        Central Font Module - TTF/OTF rasterization into UI atlases

        Rules
        ================================================================================
        - Call Memory_Initialize() first, then Font_Initialize(), from the
                        main thread. Font_Shutdown() before Renderer_Shutdown() and
                        Memory_Shutdown() (every font owns a renderer texture).
        - Loading additionally needs Renderer_Initialize() (the atlas upload)
                        and, through Font_Load, FileSystem_Initialize(); everything runs
                        on the thread that initialized the module.
        - Every font must be destroyed with Font_Destroy before
                        Font_Shutdown; survivors surface in the memory module's
                        shutdown report.
        - The glyph data of a loaded font is immutable; the atlas is baked
                        once at load. Bake and measure are read-only and safe from
                        any thread once the font exists.
        - Failures never crash the process: functions return NULL / false / 0.
                        The module is silent; the reason of the last failure is
                        available from Font_GetLastError().

        Notes
        ================================================================================
        - stb_truetype (Kernel\ThirdParty\Stb) rasterizes the requested
                        codepoint ranges at one pixel height into one atlas: coverage
                        in the alpha channel, white in rgb, uploaded as a linear
                        (non-sRGB) texture. The UI overlay multiplies the atlas with
                        the per-quad color, so one font shades any color.
        - Text is UTF-8; codepoints outside every requested range are skipped
                        (they advance nothing, so mixed content stays aligned). The
                        line height of a '\n' is the font's height metric.
        - The atlas starts at 256x256 and doubles (up to 2048x2048) until every
                        glyph of every range fits; the metrics report the final size.
        - Quads are emitted baseline-relative through a callback sink, so the
                        module depends on no UI framework: the editor pushes them into
                        the renderer overlay, anything else can consume them.

        Build
        ================================================================================
        - Part of the Kernel project (Kernel\Font\Font.c); include Font.h and
                        link Kernel.lib / import Kernel.dll.
*/

#include "../Utils/Types.h"

#include "../Memory/Memory.h"
#include "../Renderer/Renderer.h"

// Longest path (or error line) the module copies into its own storage.
#define FONT_MAX_STRING 264

// Codepoint ranges one atlas bakes (inclusive bounds). The editor's icon
// font needs one range per icon codepoint cluster, so the cap is generous.
#define FONT_MAX_RANGES 96

typedef struct FontParams
{
        STR Name; // optional, copied into memory reports ("font" when NULL)
} FontParams;

/* Create the module's internal gp allocator. Returns false when the memory
 * module is not initialized or the allocator cannot be created. Calling it
 * again while initialized returns true without touching the state. */
Bool Font_Initialize(const FontParams* Params);

/* Destroy the internal allocator (every font must be destroyed by now;
 * survivors surface in the memory module's shutdown report). Safe to call
 * twice. */
void Font_Shutdown();

Bool Font_IsInitialized();

/* Human readable reason of the last failed load. Empty after a successful
 * call; valid for the process lifetime. */
const C8* Font_GetLastError();

// Fonts

typedef struct Font Font; // opaque: the baked atlas and its glyph metrics

// One inclusive codepoint range the atlas bakes, e.g. { 0x20, 0x7E }.
typedef struct FontGlyphRange
{
        U32 First;
        U32 Last; // >= First
} FontGlyphRange;

/* Rasterize a TTF or OTF from memory (copied, the caller frees its buffer):
 * every codepoint of every range at PixelHeight into one atlas texture.
 * RangeCount may be 0 (nothing baked, the font still measures spaces).
 * Returns NULL before initialization, on undecodable font data or when no
 * atlas size up to the cap fits (the reason lands in Font_GetLastError). */
Font* Font_LoadMemory(const void* Data, ISize Size, F32 PixelHeight, const FontGlyphRange* Ranges, U32 RangeCount);

/* Same from a file path through the file system module. */
Font* Font_Load(STR Path, F32 PixelHeight, const FontGlyphRange* Ranges, U32 RangeCount);

/* Destroy the atlas texture and the font. NULL-safe; must run before
 * Renderer_Shutdown (the font owns a renderer texture). */
void Font_Destroy(Font* FontData);

/* The atlas texture of the font, for the UI overlay batches. NULL never
 * happens for a loaded font (the object owns it). */
RendererTexture* Font_GetAtlas(const Font* FontData);

// Metrics (pixels of the requested PixelHeight)

F32 Font_GetPixelHeight(const Font* FontData); // the requested height
F32 Font_GetLineHeight(const Font* FontData); // one line advance ('\n')
F32 Font_GetAscender(const Font* FontData); // baseline to the tops (about)
U32 Font_GetAtlasWidth(const Font* FontData);
U32 Font_GetAtlasHeight(const Font* FontData);

// Layout

/* Width of the UTF-8 Text in pixels on one line (0 for empty input). */
F32 Font_MeasureText(const Font* FontData, STR Text);

/* One glyph quad of Font_BakeText, baseline-relative pixel coordinates:
 * the editor adds the draw position, a color and pushes it to the overlay. */
typedef struct FontQuad
{
        F32 X0; // left edge
        F32 Y0; // top edge (above the baseline, y grows down)
        F32 X1;
        F32 Y1;
        F32 U0; // atlas uv
        F32 V0;
        F32 U1;
        F32 V1;
} FontQuad;

/* Called once per rendered glyph; Codepoint lets the sink map icons or
 * handle special glyphs (a space emits no callback). */
typedef void (*FontQuadFn)(void* UserData, U32 Codepoint, const FontQuad* Quad);

/* Walk the UTF-8 Text and emit every glyph quad through Sink: X, Y name the
 * top-left of the first line, '\n' advances by the line height. Skips
 * codepoints outside the baked ranges. NULL-safe. */
void Font_BakeText(const Font* FontData, STR Text, F32 X, F32 Y, FontQuadFn Sink, void* UserData);
