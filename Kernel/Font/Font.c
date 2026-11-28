/*
        Font.c - module lifetime, the stb_truetype atlas bake and the text
        layout helpers (measure and quad emission) of the font module.
*/

#include "Font.h"

#include "../FileSystem/FileSystem.h"

#include "../ThirdParty/Utf8/utf8.h"

#define STB_RECT_PACK_IMPLEMENTATION
#include "../ThirdParty/Stb/stb_rect_pack.h"
#define STB_TRUETYPE_IMPLEMENTATION
#include "../ThirdParty/Stb/stb_truetype.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// Atlas side the bake starts at, and the cap it doubles up to.
#define FONT_ATLAS_MIN_SIDE 256
#define FONT_ATLAS_MAX_SIDE 2048

// Module state

typedef struct FontState
{
        volatile long Initialized;
        MemoryGp* Gp;
        C8 LastError[FONT_MAX_STRING];
} FontState;

static FontState GlobalFont;

// One baked codepoint range: the packed metrics stb_truetype reports per
// glyph. The array is the range's chars back to back (First..Last).
typedef struct FontRange
{
        U32 First;
        U32 Last;
        stbtt_packedchar* Chars;
} FontRange;

struct Font
{
        U8* Data; // the copied font file, the stbtt_fontinfo points into it
        stbtt_fontinfo Info;
        FontRange Ranges[FONT_MAX_RANGES];
        U32 RangeCount;
        RendererTexture* Atlas;
        F32 PixelHeight;
        F32 LineHeight;
        F32 Ascender;
        U32 AtlasWidth;
        U32 AtlasHeight;
};

// Module lifetime

Bool Font_Initialize(const FontParams* Params)
{
        MemoryGpParams GpParams;

        if (GlobalFont.Initialized)
        {
                return true;
        }
        if (!Memory_IsInitialized())
        {
                return false;
        }
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = (Params && Params->Name) ? Params->Name : "font";
        GlobalFont.Gp = MemoryGp_Create(&GpParams);
        if (GlobalFont.Gp == NULL)
        {
                return false;
        }
        GlobalFont.LastError[0] = '\0';
        GlobalFont.Initialized = 1;
        return true;
}

void Font_Shutdown()
{
        if (!GlobalFont.Initialized)
        {
                return;
        }
        MemoryGp_Destroy(GlobalFont.Gp);
        GlobalFont.Gp = NULL;
        GlobalFont.Initialized = 0;
}

Bool Font_IsInitialized()
{
        return GlobalFont.Initialized != 0;
}

const C8* Font_GetLastError()
{
        return GlobalFont.LastError;
}

static void FontSetError(const C8* Format, ...)
{
        va_list Arguments;

        va_start(Arguments, Format);
        vsnprintf(GlobalFont.LastError, sizeof(GlobalFont.LastError), Format, Arguments);
        va_end(Arguments);
}

// Loading

/* The stbtt_pack_range table of one bake attempt: one per FontGlyphRange,
 * pointing into the stbtt_packedchar arrays the font owns. */

static Bool FontBake(Font* FontData, U32 Side)
{
        stbtt_pack_context Pack;
        stbtt_pack_range PackRanges[FONT_MAX_RANGES];
        U8* Coverage;
        U32* Pixels;
        RendererTextureParams TextureParams;
        U32 R;
        Bool Ok = true;

        Coverage = (U8*)MemoryGp_Alloc(GlobalFont.Gp, (ISize)Side * (ISize)Side, MemoryTagAssets);
        if (Coverage == NULL)
        {
                FontSetError("atlas allocation failed");
                return false;
        }
        memset(Coverage, 0, (USize)Side * (USize)Side);
        if (!stbtt_PackBegin(&Pack, Coverage, (int)Side, (int)Side, 0, 1, NULL))
        {
                MemoryGp_Free(GlobalFont.Gp, Coverage);
                FontSetError("pack context creation failed");
                return false;
        }
        memset(PackRanges, 0, sizeof(PackRanges));
        for (R = 0; R < FontData->RangeCount; ++R)
        {
                U32 Count = FontData->Ranges[R].Last - FontData->Ranges[R].First + 1;

                PackRanges[R].first_unicode_codepoint_in_range = (int)FontData->Ranges[R].First;
                PackRanges[R].array_of_unicode_codepoints = NULL;
                PackRanges[R].num_chars = (int)Count;
                PackRanges[R].chardata_for_range = FontData->Ranges[R].Chars;
                // STBTT_POINT_SIZE maps the em to the pixel size; a positive
                // size would map the ascent-descent span instead (about 30%
                // smaller for Poppins, whose span is 1.4 em)
                PackRanges[R].font_size = STBTT_POINT_SIZE(FontData->PixelHeight);
        }
        // an empty range list still bakes (a font without glyphs measures text)
        if (!stbtt_PackFontRanges(&Pack, FontData->Data, 0, PackRanges, (int)FontData->RangeCount))
        {
                Ok = false; // does not fit at this side, the caller doubles it
        }
        stbtt_PackEnd(&Pack);
        if (!Ok)
        {
                MemoryGp_Free(GlobalFont.Gp, Coverage);
                return false;
        }

        // coverage -> white rgb, alpha coverage (the overlay multiplies the
        // per-quad color over it)
        Pixels = (U32*)MemoryGp_Alloc(GlobalFont.Gp, (ISize)Side * (ISize)Side * 4, MemoryTagAssets);
        if (Pixels == NULL)
        {
                MemoryGp_Free(GlobalFont.Gp, Coverage);
                FontSetError("atlas allocation failed");
                return false;
        }
        {
                U32 I;

                for (I = 0; I < Side * Side; ++I)
                {
                        Pixels[I] = ((U32)Coverage[I]) << 24 | 0x00FFFFFF;
                }
        }
        memset(&TextureParams, 0, sizeof(TextureParams));
        TextureParams.Pixels = Pixels;
        TextureParams.Width = Side;
        TextureParams.Height = Side;
        TextureParams.Srgb = false;
        TextureParams.Mipmaps = false;
        if (FontData->Atlas != NULL)
        {
                RendererTexture_Destroy(FontData->Atlas); // a previous bake's texture must not leak on the retry
                FontData->Atlas = NULL;
        }
        FontData->Atlas = RendererTexture_Create(&TextureParams);
        MemoryGp_Free(GlobalFont.Gp, Pixels);
        MemoryGp_Free(GlobalFont.Gp, Coverage);
        if (FontData->Atlas == NULL)
        {
                FontSetError("atlas texture upload failed");
                return false;
        }
        FontData->AtlasWidth = Side;
        FontData->AtlasHeight = Side;
        return true;
}

Font* Font_LoadMemory(const void* Data, ISize Size, F32 PixelHeight, const FontGlyphRange* Ranges, U32 RangeCount)
{
        Font* FontData;
        U32 Side;
        U32 R;

        if (!GlobalFont.Initialized)
        {
                FontSetError("font module is not initialized");
                return NULL;
        }
        if (Data == NULL || Size <= 0 || PixelHeight <= 0.0f || RangeCount > FONT_MAX_RANGES
                || (Ranges == NULL && RangeCount > 0))
        {
                FontSetError("invalid font input");
                return NULL;
        }
        FontData = (Font*)MemoryGp_Alloc(GlobalFont.Gp, (ISize)sizeof(Font), MemoryTagAssets);
        if (FontData == NULL)
        {
                FontSetError("font allocation failed");
                return NULL;
        }
        memset(FontData, 0, sizeof(*FontData));
        FontData->Data = (U8*)MemoryGp_Alloc(GlobalFont.Gp, Size, MemoryTagAssets);
        if (FontData->Data == NULL)
        {
                MemoryGp_Free(GlobalFont.Gp, FontData);
                FontSetError("font data allocation failed");
                return NULL;
        }
        memcpy(FontData->Data, Data, (USize)Size);
        if (!stbtt_InitFont(&FontData->Info, FontData->Data, 0))
        {
                MemoryGp_Free(GlobalFont.Gp, FontData->Data);
                MemoryGp_Free(GlobalFont.Gp, FontData);
                FontSetError("the font data cannot be decoded");
                return NULL;
        }
        FontData->PixelHeight = PixelHeight;
        {
                F32 Scale = stbtt_ScaleForMappingEmToPixels(&FontData->Info, PixelHeight);
                int Ascent = 0;
                int Descent = 0;
                int LineGap = 0;

                stbtt_GetFontVMetrics(&FontData->Info, &Ascent, &Descent, &LineGap);
                FontData->Ascender = (F32)Ascent * Scale;
                FontData->LineHeight = (F32)(Ascent - Descent + LineGap) * Scale;
        }
        FontData->RangeCount = RangeCount;
        for (R = 0; R < RangeCount; ++R)
        {
                U32 Count = Ranges[R].Last - Ranges[R].First + 1;

                if (Ranges[R].Last < Ranges[R].First || Count > 0x10000)
                {
                        FontData->RangeCount = R; // destroy only what was allocated
                        Font_Destroy(FontData);
                        FontSetError("invalid glyph range %u", R);
                        return NULL;
                }
                FontData->Ranges[R].First = Ranges[R].First;
                FontData->Ranges[R].Last = Ranges[R].Last;
                FontData->Ranges[R].Chars = (stbtt_packedchar*)MemoryGp_Alloc(GlobalFont.Gp,
                        (ISize)Count * (ISize)sizeof(stbtt_packedchar), MemoryTagAssets);
                if (FontData->Ranges[R].Chars == NULL)
                {
                        FontData->RangeCount = R + 1;
                        Font_Destroy(FontData);
                        FontSetError("glyph range allocation failed");
                        return NULL;
                }
                memset(FontData->Ranges[R].Chars, 0, (USize)Count * sizeof(stbtt_packedchar));
        }
        for (Side = FONT_ATLAS_MIN_SIDE; Side <= FONT_ATLAS_MAX_SIDE; Side *= 2)
        {
                if (FontBake(FontData, Side))
                {
                        return FontData;
                }
                if (FontData->Atlas != NULL) // the bake failed at the upload, not the fit
                {
                        Font_Destroy(FontData);
                        return NULL;
                }
        }
        Font_Destroy(FontData);
        FontSetError("the glyph ranges do not fit a %ux%u atlas", FONT_ATLAS_MAX_SIDE, FONT_ATLAS_MAX_SIDE);
        return NULL;
}

Font* Font_Load(STR Path, F32 PixelHeight, const FontGlyphRange* Ranges, U32 RangeCount)
{
        ISize Size = 0;
        void* Data = NULL;

        if (!GlobalFont.Initialized)
        {
                FontSetError("font module is not initialized");
                return NULL;
        }
        if (!FileSystem_IsInitialized())
        {
                FontSetError("file system module is not initialized");
                return NULL;
        }
        if (Path == NULL || Path[0] == '\0')
        {
                FontSetError("invalid path");
                return NULL;
        }
        if (!FileSystem_ReadFile(GlobalFont.Gp, Path, &Size, &Data, MemoryTagAssets) || Data == NULL || Size <= 0)
        {
                if (Data)
                {
                        MemoryGp_Free(GlobalFont.Gp, Data);
                }
                FontSetError("'%s' is missing or unreadable", Path);
                return NULL;
        }
        {
                Font* Result = Font_LoadMemory(Data, Size, PixelHeight, Ranges, RangeCount);

                MemoryGp_Free(GlobalFont.Gp, Data);
                return Result;
        }
}

void Font_Destroy(Font* FontData)
{
        U32 R;

        if (FontData == NULL)
        {
                return;
        }
        if (FontData->Atlas)
        {
                RendererTexture_Destroy(FontData->Atlas);
        }
        for (R = 0; R < FontData->RangeCount; ++R)
        {
                if (FontData->Ranges[R].Chars)
                {
                        MemoryGp_Free(GlobalFont.Gp, FontData->Ranges[R].Chars);
                }
        }
        if (FontData->Data)
        {
                MemoryGp_Free(GlobalFont.Gp, FontData->Data);
        }
        MemoryGp_Free(GlobalFont.Gp, FontData);
}

RendererTexture* Font_GetAtlas(const Font* FontData)
{
        return FontData ? FontData->Atlas : NULL;
}

// Metrics

F32 Font_GetPixelHeight(const Font* FontData)
{
        return FontData ? FontData->PixelHeight : 0.0f;
}

F32 Font_GetLineHeight(const Font* FontData)
{
        return FontData ? FontData->LineHeight : 0.0f;
}

F32 Font_GetAscender(const Font* FontData)
{
        return FontData ? FontData->Ascender : 0.0f;
}

U32 Font_GetAtlasWidth(const Font* FontData)
{
        return FontData ? FontData->AtlasWidth : 0;
}

U32 Font_GetAtlasHeight(const Font* FontData)
{
        return FontData ? FontData->AtlasHeight : 0;
}

// Layout

/* The packed char of a codepoint, or NULL outside every range. */

static const stbtt_packedchar* FontFindGlyph(const Font* FontData, U32 Codepoint, const FontRange** OutRange)
{
        U32 R;

        for (R = 0; R < FontData->RangeCount; ++R)
        {
                if (Codepoint >= FontData->Ranges[R].First && Codepoint <= FontData->Ranges[R].Last)
                {
                        *OutRange = &FontData->Ranges[R];
                        return &FontData->Ranges[R].Chars[Codepoint - FontData->Ranges[R].First];
                }
        }
        return NULL;
}

F32 Font_MeasureText(const Font* FontData, STR Text)
{
        F32 Width = 0.0f;
        F32 PenX = 0.0f;
        const C8* Cursor;

        if (FontData == NULL || Text == NULL)
        {
                return 0.0f;
        }
        Cursor = Text;
        while (*Cursor != '\0')
        {
                utf8_int32_t Codepoint = 0;
                const FontRange* Range = NULL;
                const stbtt_packedchar* Glyph = NULL;
                F32 Advance = 0.0f;

                Cursor = (const C8*)utf8codepoint(Cursor, &Codepoint);
                if (Codepoint == '\n')
                {
                        Width = Width > PenX ? Width : PenX;
                        PenX = 0.0f;
                        continue;
                }
                Glyph = FontFindGlyph(FontData, (U32)Codepoint, &Range);
                if (Glyph == NULL)
                {
                        continue;
                }
                {
                        F32 X = 0.0f;
                        F32 Y = 0.0f;
                        stbtt_aligned_quad Quad;

                        stbtt_GetPackedQuad(Range->Chars, (int)FontData->AtlasWidth, (int)FontData->AtlasHeight,
                                (int)((U32)Codepoint - Range->First), &X, &Y, &Quad, 0);
                        Advance = X; // GetPackedQuad advanced a fresh pen by the glyph
                }
                PenX += Advance;
        }
        return Width > PenX ? Width : PenX;
}

void Font_BakeText(const Font* FontData, STR Text, F32 X, F32 Y, FontQuadFn Sink, void* UserData)
{
        F32 PenX;
        F32 Baseline;
        const C8* Cursor;

        if (FontData == NULL || Text == NULL || Sink == NULL)
        {
                return;
        }
        PenX = X;
        Baseline = Y + FontData->Ascender;
        Cursor = Text;
        while (*Cursor != '\0')
        {
                utf8_int32_t Codepoint = 0;
                const FontRange* Range = NULL;
                const stbtt_packedchar* Glyph = NULL;

                Cursor = (const C8*)utf8codepoint(Cursor, &Codepoint);
                if (Codepoint == '\n')
                {
                        PenX = X;
                        Baseline += FontData->LineHeight;
                        continue;
                }
                Glyph = FontFindGlyph(FontData, (U32)Codepoint, &Range);
                if (Glyph == NULL)
                {
                        continue; // outside every baked range: nothing renders, nothing advances
                }
                {
                        stbtt_aligned_quad Quad;

                        stbtt_GetPackedQuad(Range->Chars, (int)FontData->AtlasWidth, (int)FontData->AtlasHeight,
                                (int)((U32)Codepoint - Range->First), &PenX, &Baseline, &Quad, 0);
                        if (Codepoint != ' ')
                        {
                                FontQuad Out;

                                Out.X0 = Quad.x0;
                                Out.Y0 = Quad.y0;
                                Out.X1 = Quad.x1;
                                Out.Y1 = Quad.y1;
                                Out.U0 = Quad.s0;
                                Out.V0 = Quad.t0;
                                Out.U1 = Quad.s1;
                                Out.V1 = Quad.t1;
                                Sink(UserData, (U32)Codepoint, &Out);
                        }
                }
        }
}
