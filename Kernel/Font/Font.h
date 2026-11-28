#pragma once

/*
        Font module - TTF/OTF rasterization into UI atlases.

        Initialize after Memory and Renderer, destroy every font before
        Renderer_Shutdown. Loads additionally need FileSystem for Font_Load.
        Everything runs on the initializing thread; a loaded font is immutable
        and safe to read from any thread. Failures return NULL / false and the
        reason lands in Font_GetLastError.
*/

#include "../Utils/Types.h"

#include "../Memory/Memory.h"
#include "../Renderer/Renderer.h"

// Longest path or error line the module copies into its own storage.
#define FONT_MAX_STRING 264

// Codepoint ranges one atlas bakes; the icon font needs one per cluster.
#define FONT_MAX_RANGES 96

typedef struct FontParams
{
        STR Name;
} FontParams;

Bool Font_Initialize(const FontParams* Params);
void Font_Shutdown();
Bool Font_IsInitialized();
const C8* Font_GetLastError();

// Fonts

typedef struct Font Font;

// One inclusive codepoint range the atlas bakes, e.g. { 0x20, 0x7E }.
typedef struct FontGlyphRange
{
        U32 First;
        U32 Last;
} FontGlyphRange;

/* Rasterize a TTF or OTF from memory (copied): every codepoint of every
 * range at one em of PixelHeight into one atlas. Returns NULL on bad input,
 * undecodable data or when no atlas size up to the cap fits. */
Font* Font_LoadMemory(const void* Data, ISize Size, F32 PixelHeight, const FontGlyphRange* Ranges, U32 RangeCount);
Font* Font_Load(STR Path, F32 PixelHeight, const FontGlyphRange* Ranges, U32 RangeCount);
void Font_Destroy(Font* FontData);
RendererTexture* Font_GetAtlas(const Font* FontData);

// Metrics, pixels of the em size

F32 Font_GetPixelHeight(const Font* FontData);
F32 Font_GetLineHeight(const Font* FontData); // one line advance
F32 Font_GetAscender(const Font* FontData); // baseline to the line top
U32 Font_GetAtlasWidth(const Font* FontData);
U32 Font_GetAtlasHeight(const Font* FontData);

// Layout

/* Width of the UTF-8 Text in pixels on one line (0 for empty input). */
F32 Font_MeasureText(const Font* FontData, STR Text);

/* One glyph quad of Font_BakeText, baseline-relative pixel coordinates. */
typedef struct FontQuad
{
        F32 X0;
        F32 Y0;
        F32 X1;
        F32 Y1;
        F32 U0;
        F32 V0;
        F32 U1;
        F32 V1;
} FontQuad;

typedef void (*FontQuadFn)(void* UserData, U32 Codepoint, const FontQuad* Quad);

/* Walk the UTF-8 Text and emit every glyph quad through Sink: X, Y name the
 * top-left of the first line, '\n' advances by the line height. Codepoints
 * outside the baked ranges are skipped. NULL-safe. */
void Font_BakeText(const Font* FontData, STR Text, F32 X, F32 Y, FontQuadFn Sink, void* UserData);
