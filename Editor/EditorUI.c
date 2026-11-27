/*
        EditorUI.c - the immediate mode UI of the editor: theme, fonts, the
        layered quad lists (solids, images, text, icons), the widget set and
        the overlay flush that pushes the layers into the renderer.
*/

#include "EditorUI.h"
#include "EditorFontData.h"
#include "EditorIcons.h"

#include <stdio.h>
#include <stdlib.h>

// Glyph ranges of the embedded fonts. Poppins covers Latin plus the common
// typography; the icon font bakes one range per icon codepoint cluster.
static const FontGlyphRange EditorPoppinsRanges[] =
{
        { 0x20, 0x7E }, { 0xA0, 0xFF }, { 0x2013, 0x2014 }, { 0x2018, 0x2019 },
        { 0x201C, 0x201D }, { 0x2026, 0x2026 }, { 0x20AC, 0x20AC }, { 0x2122, 0x2122 }
};

static const FontGlyphRange EditorIconRanges[] =
{
        { 0xEA13, 0xEA13 }, { 0xEA21, 0xEA21 }, { 0xEA3C, 0xEA3C }, { 0xEA4E, 0xEA4E },
        { 0xEA58, 0xEA58 }, { 0xEA5A, 0xEA5A }, { 0xEA60, 0xEA60 }, { 0xEA64, 0xEA64 },
        { 0xEA6C, 0xEA6C }, { 0xEA6E, 0xEA6E }, { 0xEA78, 0xEA78 }, { 0xEA7C, 0xEA7C },
        { 0xEAE5, 0xEAE5 }, { 0xEB31, 0xEB31 }, { 0xEB7B, 0xEB7C }, { 0xEB7F, 0xEB7F },
        { 0xEB99, 0xEB99 }, { 0xEBA9, 0xEBA9 }, { 0xEC0A, 0xEC0A }, { 0xEC2A, 0xEC2A },
        { 0xEC54, 0xEC54 }, { 0xEC62, 0xEC62 }, { 0xEC86, 0xEC86 }, { 0xECA1, 0xECA1 },
        { 0xECB5, 0xECB5 }, { 0xECB7, 0xECB7 }, { 0xECC9, 0xECC9 }, { 0xECD5, 0xECD5 },
        { 0xECEB, 0xECEB }, { 0xED0F, 0xED0F }, { 0xED27, 0xED27 }, { 0xED3B, 0xED3B },
        { 0xED3D, 0xED3D }, { 0xED4C, 0xED4C }, { 0xED52, 0xED52 }, { 0xED5A, 0xED5A },
        { 0xED70, 0xED70 }, { 0xED9C, 0xED9C }, { 0xEDCF, 0xEDCF }, { 0xEDDF, 0xEDDF },
        { 0xEDEF, 0xEDEF }, { 0xEE1F, 0xEE1F }, { 0xEE47, 0xEE47 }, { 0xEE4B, 0xEE4B },
        { 0xEE59, 0xEE59 }, { 0xEE95, 0xEE95 }, { 0xEE9B, 0xEE9B }, { 0xEEA9, 0xEEA9 },
        { 0xEEB2, 0xEEB2 }, { 0xEECE, 0xEECE }, { 0xEED2, 0xEED2 }, { 0xEF06, 0xEF06 },
        { 0xEF79, 0xEF79 }, { 0xEFC1, 0xEFC1 }, { 0xEFC5, 0xEFC5 }, { 0xEFD8, 0xEFD8 },
        { 0xF00B, 0xF00B }, { 0xF064, 0xF064 }, { 0xF0B1, 0xF0B1 }, { 0xF0B3, 0xF0B3 },
        { 0xF0D1, 0xF0D1 }, { 0xF0E6, 0xF0E6 }, { 0xF15F, 0xF15F }, { 0xF181, 0xF181 },
        { 0xF18B, 0xF18B }, { 0xF1AF, 0xF1AF }, { 0xF1BF, 0xF1BF }, { 0xF1F8, 0xF1F8 },
        { 0xF20F, 0xF20F }, { 0xF21B, 0xF21B }, { 0xF24A, 0xF24A }, { 0xF2DB, 0xF2DB },
        { 0xF2DD, 0xF2DD }, { 0xF2F5, 0xF2F5 }, { 0xF36B, 0xF36B }, { 0xF3DB, 0xF3DB }
};

// Lifetime

Bool EditorUi_Initialize(EditorUi* Ui)
{
        memset(Ui, 0, sizeof(*Ui));

        // the theme: GitHub Primer dark nudged towards a calmer blue-slate
        Ui->Theme.Window = EDITOR_COLOR(0x0D1220, 0xFF);
        Ui->Theme.Viewport = EDITOR_COLOR(0x0A0E18, 0xFF);
        Ui->Theme.Panel = EDITOR_COLOR(0x141A26, 0xFF);
        Ui->Theme.PanelRaised = EDITOR_COLOR(0x1A2230, 0xFF);
        Ui->Theme.PanelOverlay = EDITOR_COLOR(0x1D2635, 0xFF);
        Ui->Theme.Border = EDITOR_COLOR(0x293448, 0xFF);
        Ui->Theme.BorderStrong = EDITOR_COLOR(0x3A4A63, 0xFF);
        Ui->Theme.Text = EDITOR_COLOR(0xE6EDF3, 0xFF);
        Ui->Theme.TextMuted = EDITOR_COLOR(0x9AA8BD, 0xFF);
        Ui->Theme.TextFaint = EDITOR_COLOR(0x66748C, 0xFF);
        Ui->Theme.Accent = EDITOR_COLOR(0x539BF5, 0xFF);
        Ui->Theme.AccentHover = EDITOR_COLOR(0x6CB0FF, 0xFF);
        Ui->Theme.AccentDim = EDITOR_COLOR(0x539BF5, 0x33);
        Ui->Theme.Button = EDITOR_COLOR(0x1F2937, 0xFF);
        Ui->Theme.ButtonHover = EDITOR_COLOR(0x2B3850, 0xFF);
        Ui->Theme.ButtonActive = EDITOR_COLOR(0x35476A, 0xFF);
        Ui->Theme.Primary = EDITOR_COLOR(0x2F81F7, 0xFF);
        Ui->Theme.PrimaryHover = EDITOR_COLOR(0x4493F8, 0xFF);
        Ui->Theme.Danger = EDITOR_COLOR(0xF8514D, 0xFF);
        Ui->Theme.DangerHover = EDITOR_COLOR(0xFF6B67, 0xFF);
        Ui->Theme.Success = EDITOR_COLOR(0x3FB950, 0xFF);
        Ui->Theme.Warning = EDITOR_COLOR(0xD29922, 0xFF);
        Ui->Theme.Field = EDITOR_COLOR(0x0D1117, 0xFF);
        Ui->Theme.FieldFocus = EDITOR_COLOR(0x101726, 0xFF);
        Ui->Theme.RowHover = EDITOR_COLOR(0xFFFFFF, 0x12);
        Ui->Theme.RowSelected = EDITOR_COLOR(0x539BF5, 0x30);
        Ui->Theme.ScrollBar = EDITOR_COLOR(0x2C3A52, 0xFF);
        Ui->Theme.ScrollBarHover = EDITOR_COLOR(0x3D4F6D, 0xFF);
        Ui->Theme.SwatchBorder = EDITOR_COLOR(0x3A4A63, 0xFF);

        Ui->Fonts.Body = Font_LoadMemory(EditorFontPoppinsRegular, (ISize)EditorFontPoppinsRegularSize,
                13.0f, EditorPoppinsRanges, (U32)(sizeof(EditorPoppinsRanges) / sizeof(EditorPoppinsRanges[0])));
        Ui->Fonts.BodySmall = Font_LoadMemory(EditorFontPoppinsRegular, (ISize)EditorFontPoppinsRegularSize,
                11.0f, EditorPoppinsRanges, (U32)(sizeof(EditorPoppinsRanges) / sizeof(EditorPoppinsRanges[0])));
        Ui->Fonts.Heading = Font_LoadMemory(EditorFontPoppinsSemiBold, (ISize)EditorFontPoppinsSemiBoldSize,
                13.0f, EditorPoppinsRanges, (U32)(sizeof(EditorPoppinsRanges) / sizeof(EditorPoppinsRanges[0])));
        Ui->Fonts.Icons = Font_LoadMemory(EditorFontRemixIcon, (ISize)EditorFontRemixIconSize,
                15.0f, EditorIconRanges, (U32)(sizeof(EditorIconRanges) / sizeof(EditorIconRanges[0])));
        Ui->Fonts.IconsLarge = Font_LoadMemory(EditorFontRemixIcon, (ISize)EditorFontRemixIconSize,
                18.0f, EditorIconRanges, (U32)(sizeof(EditorIconRanges) / sizeof(EditorIconRanges[0])));
        return Ui->Fonts.Body != NULL && Ui->Fonts.BodySmall != NULL && Ui->Fonts.Heading != NULL
                && Ui->Fonts.Icons != NULL && Ui->Fonts.IconsLarge != NULL;
}

void EditorUi_Shutdown(EditorUi* Ui)
{
        if (Ui->Fonts.BodySmall)
        {
                Font_Destroy(Ui->Fonts.BodySmall);
        }
        if (Ui->Fonts.Body)
        {
                Font_Destroy(Ui->Fonts.Body);
        }
        if (Ui->Fonts.Heading)
        {
                Font_Destroy(Ui->Fonts.Heading);
        }
        if (Ui->Fonts.Icons)
        {
                Font_Destroy(Ui->Fonts.Icons);
        }
        if (Ui->Fonts.IconsLarge)
        {
                Font_Destroy(Ui->Fonts.IconsLarge);
        }
        if (Ui->Solids)
        {
                free(Ui->Solids);
        }
        if (Ui->Images)
        {
                free(Ui->Images);
        }
        if (Ui->Texts)
        {
                free(Ui->Texts);
        }
        if (Ui->Icons)
        {
                free(Ui->Icons);
        }
        memset(Ui, 0, sizeof(*Ui));
}

// Quad lists (realloc growth: the editor owns these, outside any module gp)

static EditorQuad* EditorUiPush(EditorQuad** List, U32* Count, U32* Capacity)
{
        if (*Count >= *Capacity)
        {
                U32 NewCapacity = *Capacity ? *Capacity * 2 : 512;
                EditorQuad* NewList = (EditorQuad*)realloc(*List, (USize)NewCapacity * sizeof(EditorQuad));

                if (NewList == NULL)
                {
                        return NULL;
                }
                *List = NewList;
                *Capacity = NewCapacity;
        }
        ++*Count;
        return &(*List)[*Count - 1];
}

static void EditorUiQuad(EditorQuad** List, U32* Count, U32* Capacity, F32 X, F32 Y, F32 Width, F32 Height, EditorRect Clip, F32 U0, F32 V0, F32 U1, F32 V1, U32 Color, RendererTexture* Texture)
{
        EditorQuad* Quad = EditorUiPush(List, Count, Capacity);

        if (Quad == NULL)
        {
                return;
        }
        Quad->X0 = X;
        Quad->Y0 = Y;
        Quad->X1 = X + Width;
        Quad->Y1 = Y + Height;
        Quad->U0 = U0;
        Quad->V0 = V0;
        Quad->U1 = U1;
        Quad->V1 = V1;
        Quad->Color = Color;
        Quad->Texture = Texture;
        Quad->Clip = Clip;
}

// Events and frame

void EditorUi_Event(EditorUi* Ui, const UiEvent* Event)
{
        if (Ui == NULL || Event == NULL)
        {
                return;
        }
        switch (Event->Type)
        {
                case UiEventMouseMove:
                        Ui->Input.MouseX = (F32)Event->X;
                        Ui->Input.MouseY = (F32)Event->Y;
                        break;
                case UiEventMouseDown:
                        if (Event->Key >= 0x01 && Event->Key <= 0x03)
                        {
                                Ui->Input.MouseDown[Event->Key - 1] = true;
                        }
                        break;
                case UiEventMouseUp:
                        if (Event->Key >= 0x01 && Event->Key <= 0x03)
                        {
                                Ui->Input.MouseDown[Event->Key - 1] = false;
                        }
                        break;
                case UiEventMouseDoubleClick:
                        if (Event->Key >= 0x01 && Event->Key <= 0x03)
                        {
                                Ui->Input.MouseDouble[Event->Key - 1] = true;
                        }
                        break;
                case UiEventMouseWheel:
                        Ui->Input.Wheel += (F32)Event->WheelDelta / 120.0f;
                        break;
                case UiEventCharacter:
                        if (Event->Key >= 0x20 && Ui->Input.CharacterCount < 64)
                        {
                                Ui->Input.Characters[Ui->Input.CharacterCount++] = Event->Key;
                        }
                        break;
                default:
                        break;
        }
}

void EditorUi_BeginFrame(EditorUi* Ui, F32 Width, F32 Height)
{
        U32 I;

        Ui->Width = Width;
        Ui->Height = Height;
        for (I = 0; I < 256; ++I)
        {
                Bool Down = Ui_IsKeyDown(I) != false;

                Ui->Input.KeyPressed[I] = Down && !Ui->Input.KeyDown[I];
                Ui->Input.KeyDown[I] = Down;
        }
        for (I = 0; I < 3; ++I)
        {
                Ui->Input.MousePressed[I] = Ui->Input.MouseDown[I] && !Ui->Input.WasMouseDown[I];
                Ui->Input.MouseReleased[I] = !Ui->Input.MouseDown[I] && Ui->Input.WasMouseDown[I];
                Ui->Input.WasMouseDown[I] = Ui->Input.MouseDown[I];
        }
        Ui->Input.MouseDX = Ui->Input.MouseX - Ui->Input.PrevMouseX;
        Ui->Input.MouseDY = Ui->Input.MouseY - Ui->Input.PrevMouseY;
        Ui->Input.PrevMouseX = Ui->Input.MouseX;
        Ui->Input.PrevMouseY = Ui->Input.MouseY;
        if (Ui->Input.MouseDouble[0] || Ui->Input.MouseDouble[1] || Ui->Input.MouseDouble[2])
        {
                Ui->Input.MouseDouble[0] = Ui->Input.MouseDown[0]; // edges live one frame
                Ui->Input.MouseDouble[1] = Ui->Input.MouseDown[1];
                Ui->Input.MouseDouble[2] = Ui->Input.MouseDown[2];
        }
        Ui->SolidCount = 0;
        Ui->ImageCount = 0;
        Ui->TextCount = 0;
        Ui->IconCount = 0;
        ++Ui->Frame;
        Ui->Hot = Ui->HotNext;
        Ui->HotNext = 0;
        Ui->Tooltip[0] = '\0';
        Ui->Clip.X = 0.0f;
        Ui->Clip.Y = 0.0f;
        Ui->Clip.Width = Width;
        Ui->Clip.Height = Height;
        Ui->ClipDepth = 0;
        if (Ui->DropdownOpen && (Ui->Input.KeyPressed[0x1B] || Ui->Input.KeyPressed[0x0D]))
        {
                Ui->DropdownOpen = false; // Esc or Enter closes without picking
        }
}

// The flush: the dropdown and tooltip draw last, then the four layers go to
// the overlay in order (solids, images, text, icons), each merged into
// consecutive runs of the same texture and clip.

void EditorUi_Flush(EditorUi* Ui, RendererOutput* Output)
{
        RendererUiVertex Vertices[256 * 4];
        U32 Indices[256 * 6];
        EditorQuad* Layers[4];
        U32 Counts[4];
        U32 L;

        if (Ui->DropdownOpen && Ui->DropdownItems != NULL)
        {
                EditorRect Bounds = Ui->DropdownBounds;
                U32 I;

                EditorUi_Rect(Ui, Bounds, Ui->Theme.PanelOverlay);
                EditorUi_RectOutline(Ui, Bounds, Ui->Theme.BorderStrong, 1.0f);
                for (I = 0; I < Ui->DropdownCount; ++I)
                {
                        EditorRect Row = Bounds;

                        Row.Y += EDITOR_UI_ROW_HEIGHT * (F32)I;
                        Row.Height = EDITOR_UI_ROW_HEIGHT;
                        if (I == Ui->DropdownSelected)
                        {
                                Row = EditorRectShrink(Row, 2.0f);
                                EditorUi_Rect(Ui, Row, Ui->Theme.RowSelected);
                        }
                        EditorUi_Text(Ui, Row.X + EDITOR_UI_TEXT_PAD, Row.Y + 4.0f, Ui->DropdownItems[I], Ui->Fonts.Body, Ui->Theme.Text);
                }
        }
        if (Ui->Tooltip[0] != '\0')
        {
                F32 Width = EditorUi_TextWidth(Ui, Ui->Tooltip, Ui->Fonts.Body) + EDITOR_UI_TEXT_PAD * 2;
                EditorRect Box;

                Box.X = Ui->Input.MouseX + 14.0f;
                Box.Y = Ui->Input.MouseY + 18.0f;
                if (Box.X + Width > Ui->Width - 8.0f)
                {
                        Box.X = Ui->Width - 8.0f - Width;
                }
                Box.Width = Width;
                Box.Height = 22.0f;
                EditorUi_Rect(Ui, Box, Ui->Theme.PanelOverlay);
                EditorUi_RectOutline(Ui, Box, Ui->Theme.BorderStrong, 1.0f);
                EditorUi_Text(Ui, Box.X + EDITOR_UI_TEXT_PAD, Box.Y + 4.0f, Ui->Tooltip, Ui->Fonts.Body, Ui->Theme.Text);
        }

        Layers[0] = Ui->Solids;
        Counts[0] = Ui->SolidCount;
        Layers[1] = Ui->Images;
        Counts[1] = Ui->ImageCount;
        Layers[2] = Ui->Texts;
        Counts[2] = Ui->TextCount;
        Layers[3] = Ui->Icons;
        Counts[3] = Ui->IconCount;
        for (L = 0; L < 4; ++L)
        {
                U32 I = 0;

                while (I < Counts[L])
                {
                        RendererTexture* Texture = Layers[L][I].Texture;
                        EditorRect Clip = Layers[L][I].Clip;
                        RendererUiRect RendererClip;
                        U32 Quads = 0;
                        U32 Q;

                        while (I + Quads < Counts[L] && Quads < 256
                                && Layers[L][I + Quads].Texture == Texture
                                && Layers[L][I + Quads].Clip.X == Clip.X && Layers[L][I + Quads].Clip.Y == Clip.Y
                                && Layers[L][I + Quads].Clip.Width == Clip.Width && Layers[L][I + Quads].Clip.Height == Clip.Height)
                        {
                                ++Quads;
                        }
                        for (Q = 0; Q < Quads; ++Q)
                        {
                                const EditorQuad* Quad = &Layers[L][I + Q];
                                RendererUiVertex* V = &Vertices[Q * 4];
                                U32* Index = &Indices[Q * 6];

                                V[0].Position[0] = Quad->X0;
                                V[0].Position[1] = Quad->Y0;
                                V[0].Uv[0] = Quad->U0;
                                V[0].Uv[1] = Quad->V0;
                                V[0].Color = Quad->Color;
                                V[1].Position[0] = Quad->X1;
                                V[1].Position[1] = Quad->Y0;
                                V[1].Uv[0] = Quad->U1;
                                V[1].Uv[1] = Quad->V0;
                                V[1].Color = Quad->Color;
                                V[2].Position[0] = Quad->X1;
                                V[2].Position[1] = Quad->Y1;
                                V[2].Uv[0] = Quad->U1;
                                V[2].Uv[1] = Quad->V1;
                                V[2].Color = Quad->Color;
                                V[3].Position[0] = Quad->X0;
                                V[3].Position[1] = Quad->Y1;
                                V[3].Uv[0] = Quad->U0;
                                V[3].Uv[1] = Quad->V1;
                                V[3].Color = Quad->Color;
                                Index[0] = Q * 4 + 0;
                                Index[1] = Q * 4 + 1;
                                Index[2] = Q * 4 + 2;
                                Index[3] = Q * 4 + 0;
                                Index[4] = Q * 4 + 2;
                                Index[5] = Q * 4 + 3;
                        }
                        RendererClip.X = (I32)Clip.X;
                        RendererClip.Y = (I32)Clip.Y;
                        RendererClip.Width = (I32)Clip.Width;
                        RendererClip.Height = (I32)Clip.Height;
                        RendererOutput_DrawUiQuads(Output, Vertices, Quads * 4, Indices, Quads * 6, Texture, RendererClip);
                        I += Quads;
                }
        }
        Ui->Input.Wheel = 0.0f; // anything unconsumed dies with the frame
        Ui->Input.CharacterCount = 0;
        Ui->Input.MouseDouble[0] = false;
        Ui->Input.MouseDouble[1] = false;
        Ui->Input.MouseDouble[2] = false;
}

// Layout helpers

Bool EditorRectContains(EditorRect Rect, F32 X, F32 Y)
{
        return X >= Rect.X && X < Rect.X + Rect.Width && Y >= Rect.Y && Y < Rect.Y + Rect.Height;
}

EditorRect EditorRectShrink(EditorRect Rect, F32 Inset)
{
        Rect.X += Inset;
        Rect.Y += Inset;
        Rect.Width -= Inset * 2.0f;
        Rect.Height -= Inset * 2.0f;
        return Rect;
}

EditorRect EditorRectCutTop(EditorRect* Rect, F32 Height)
{
        EditorRect Slice;

        Slice.X = Rect->X;
        Slice.Y = Rect->Y;
        Slice.Width = Rect->Width;
        Slice.Height = Height;
        Rect->Y += Height;
        Rect->Height -= Height;
        return Slice;
}

EditorRect EditorRectCutBottom(EditorRect* Rect, F32 Height)
{
        EditorRect Slice;

        Slice.X = Rect->X;
        Slice.Y = Rect->Y + Rect->Height - Height;
        Slice.Width = Rect->Width;
        Slice.Height = Height;
        Rect->Height -= Height;
        return Slice;
}

EditorRect EditorRectCutLeft(EditorRect* Rect, F32 Width)
{
        EditorRect Slice;

        Slice.X = Rect->X;
        Slice.Y = Rect->Y;
        Slice.Width = Width;
        Slice.Height = Rect->Height;
        Rect->X += Width;
        Rect->Width -= Width;
        return Slice;
}

EditorRect EditorRectCutRight(EditorRect* Rect, F32 Width)
{
        EditorRect Slice;

        Slice.X = Rect->X + Rect->Width - Width;
        Slice.Y = Rect->Y;
        Slice.Width = Width;
        Slice.Height = Rect->Height;
        Rect->Width -= Width;
        return Slice;
}

U32 EditorUiId(EditorUi* Ui, STR Label, U32 Seed)
{
        U32 Hash = 2166136261u;
        const C8* Cursor = Label;

        (void)Ui;
        while (Cursor != NULL && *Cursor != '\0')
        {
                Hash = (Hash ^ (U32)(unsigned char)*Cursor) * 16777619u;
                ++Cursor;
        }
        Hash = (Hash ^ Seed) * 16777619u;
        if (Hash == 0)
        {
                Hash = 1;
        }
        return Hash;
}

// Drawing

void EditorUi_Rect(EditorUi* Ui, EditorRect Rect, EditorColor Color)
{
        EditorUiQuad(&Ui->Solids, &Ui->SolidCount, &Ui->SolidCapacity,
                Rect.X, Rect.Y, Rect.Width, Rect.Height, Ui->Clip, 0.0f, 0.0f, 0.0f, 0.0f, Color, NULL);
}

void EditorUi_RectOutline(EditorUi* Ui, EditorRect Rect, EditorColor Color, F32 Thickness)
{
        EditorRect Top = Rect;
        EditorRect Bottom = Rect;
        EditorRect Left = Rect;
        EditorRect Right = Rect;

        Top.Height = Thickness;
        Bottom.Y = Rect.Y + Rect.Height - Thickness;
        Bottom.Height = Thickness;
        Left.Width = Thickness;
        Right.X = Rect.X + Rect.Width - Thickness;
        Right.Width = Thickness;
        EditorUi_Rect(Ui, Top, Color);
        EditorUi_Rect(Ui, Bottom, Color);
        EditorUi_Rect(Ui, Left, Color);
        EditorUi_Rect(Ui, Right, Color);
}

void EditorUi_HLine(EditorUi* Ui, F32 X, F32 Y, F32 Width, EditorColor Color)
{
        EditorRect Rect;

        Rect.X = X;
        Rect.Y = Y;
        Rect.Width = Width;
        Rect.Height = 1.0f;
        EditorUi_Rect(Ui, Rect, Color);
}

void EditorUi_VLine(EditorUi* Ui, F32 X, F32 Y, F32 Height, EditorColor Color)
{
        EditorRect Rect;

        Rect.X = X;
        Rect.Y = Y;
        Rect.Width = 1.0f;
        Rect.Height = Height;
        EditorUi_Rect(Ui, Rect, Color);
}

/* The glyph sink: Font_BakeText quads land in the text or icon layer with
 * the atlas of the baked font. */

typedef struct EditorTextSink
{
        EditorUi* Ui;
        F32 X;
        F32 Y;
        EditorColor Color;
        RendererTexture* Atlas;
        EditorQuad** List;
        U32* Count;
        U32* Capacity;
} EditorTextSink;

static void EditorTextSinkQuad(void* UserData, U32 Codepoint, const FontQuad* Quad)
{
        EditorTextSink* Sink = (EditorTextSink*)UserData;
        F32 Width = Quad->X1 - Quad->X0;
        F32 Height = Quad->Y1 - Quad->Y0;

        (void)Codepoint;
        if (Width <= 0.0f || Height <= 0.0f)
        {
                return;
        }
        EditorUiQuad(Sink->List, Sink->Count, Sink->Capacity,
                Sink->X + Quad->X0, Sink->Y + Quad->Y0, Width, Height, Sink->Ui->Clip,
                Quad->U0, Quad->V0, Quad->U1, Quad->V1, Sink->Color, Sink->Atlas);
}

void EditorUi_Text(EditorUi* Ui, F32 X, F32 Y, STR Text, Font* FontData, EditorColor Color)
{
        EditorTextSink Sink;

        if (FontData == NULL || Text == NULL)
        {
                return;
        }
        Sink.Ui = Ui;
        Sink.X = X;
        Sink.Y = Y;
        Sink.Color = Color;
        Sink.Atlas = Font_GetAtlas(FontData);
        Sink.List = &Ui->Texts;
        Sink.Count = &Ui->TextCount;
        Sink.Capacity = &Ui->TextCapacity;
        Font_BakeText(FontData, Text, 0.0f, 0.0f, EditorTextSinkQuad, &Sink);
}

void EditorUi_TextRight(EditorUi* Ui, EditorRect Bounds, STR Text, Font* FontData, EditorColor Color)
{
        F32 Width = Font_MeasureText(FontData, Text);

        EditorUi_Text(Ui, Bounds.X + Bounds.Width - Width - EDITOR_UI_TEXT_PAD, Bounds.Y + 4.0f, Text, FontData, Color);
}

void EditorUi_TextClipped(EditorUi* Ui, EditorRect Bounds, STR Text, Font* FontData, EditorColor Color)
{
        C8 Truncated[EDITOR_UI_MAX_TEXT];
        F32 Ellipsis = Font_MeasureText(FontData, "\xE2\x80\xA6"); // ...
        F32 Width = Font_MeasureText(FontData, Text);
        const C8* Cursor = Text;
        U32 Written = 0;

        if (Width <= Bounds.Width - 8.0f)
        {
                EditorUi_Text(Ui, Bounds.X + EDITOR_UI_TEXT_PAD, Bounds.Y + 4.0f, Text, FontData, Color);
                return;
        }
        while (*Cursor != '\0' && Written + 4 + 1 < sizeof(Truncated))
        {
                utf8_int32_t Codepoint = 0;
                const C8* Next;
                F32 Used;

                Next = (const C8*)utf8codepoint(Cursor, &Codepoint);
                Truncated[Written] = '\0';
                Used = Font_MeasureText(FontData, Truncated);
                if (Used + (F32)(Next - Cursor) * 0.55f + Ellipsis > Bounds.Width - 8.0f)
                {
                        break;
                }
                memcpy(Truncated + Written, Cursor, (USize)(Next - Cursor));
                Written += (U32)(Next - Cursor);
                Cursor = Next;
        }
        if (Written + 3 < sizeof(Truncated))
        {
                Truncated[Written] = '\0';
                EditorUi_Text(Ui, Bounds.X + EDITOR_UI_TEXT_PAD, Bounds.Y + 4.0f, Truncated, FontData, Color);
                EditorUi_Text(Ui, Bounds.X + EDITOR_UI_TEXT_PAD + Font_MeasureText(FontData, Truncated), Bounds.Y + 4.0f, "\xE2\x80\xA6", FontData, Color);
        }
}

void EditorUi_Icon(EditorUi* Ui, F32 X, F32 Y, F32 Size, U32 Codepoint, EditorColor Color)
{
        C8 Text[8];
        U32 Written = 0;

        if (Codepoint < 0x80)
        {
                Text[Written++] = (C8)Codepoint;
        }
        else if (Codepoint < 0x800)
        {
                Text[Written++] = (C8)(0xC0 | (Codepoint >> 6));
                Text[Written++] = (C8)(0x80 | (Codepoint & 0x3F));
        }
        else if (Codepoint < 0x10000)
        {
                Text[Written++] = (C8)(0xE0 | (Codepoint >> 12));
                Text[Written++] = (C8)(0x80 | ((Codepoint >> 6) & 0x3F));
                Text[Written++] = (C8)(0x80 | (Codepoint & 0x3F));
        }
        else
        {
                Text[Written++] = (C8)(0xF0 | (Codepoint >> 18));
                Text[Written++] = (C8)(0x80 | ((Codepoint >> 12) & 0x3F));
                Text[Written++] = (C8)(0x80 | ((Codepoint >> 6) & 0x3F));
                Text[Written++] = (C8)(0x80 | (Codepoint & 0x3F));
        }
        Text[Written] = '\0';
        {
                EditorTextSink Sink;
                Font* FontData = Size >= 17.0f ? Ui->Fonts.IconsLarge : Ui->Fonts.Icons;

                Sink.Ui = Ui;
                Sink.X = X;
                Sink.Y = Y;
                Sink.Color = Color;
                Sink.Atlas = Font_GetAtlas(FontData);
                Sink.List = &Ui->Icons;
                Sink.Count = &Ui->IconCount;
                Sink.Capacity = &Ui->IconCapacity;
                Font_BakeText(FontData, Text, 0.0f, 0.0f, EditorTextSinkQuad, &Sink);
        }
}

void EditorUi_Image(EditorUi* Ui, EditorRect Rect, RendererTexture* Texture, EditorColor Tint)
{
        if (Texture == NULL)
        {
                EditorUi_Rect(Ui, Rect, Ui->Theme.PanelRaised);
                return;
        }
        EditorUiQuad(&Ui->Images, &Ui->ImageCount, &Ui->ImageCapacity,
                Rect.X, Rect.Y, Rect.Width, Rect.Height, Ui->Clip, 0.0f, 0.0f, 1.0f, 1.0f, Tint, Texture);
}

F32 EditorUi_TextWidth(EditorUi* Ui, STR Text, Font* FontData)
{
        (void)Ui;
        return Font_MeasureText(FontData, Text);
}

// Widget core

/* The shared hit test: returns true when the widget owns the mouse this
 * frame (hover). Also marks the hot widget and blocks interaction while a
 * dropdown is open (only the dropdown owner keeps input). */

static Bool EditorUiHover(EditorUi* Ui, EditorRect Rect, U32 Id)
{
        Bool Over = EditorRectContains(Rect, Ui->Input.MouseX, Ui->Input.MouseY);

        if (Ui->DropdownOpen && Ui->DropdownActive != Id)
        {
                return false;
        }
        if (Over && Ui->Active == 0)
        {
                Ui->HotNext = Id;
        }
        return Over;
}

/* Click helper: true on the release click inside (press inside, release
 * inside); consumes the press so later widgets stay inert. */

static Bool EditorUiClick(EditorUi* Ui, EditorRect Rect, U32 Id)
{
        Bool Over = EditorUiHover(Ui, Rect, Id);

        if (Ui->Input.MousePressed[0] && Over && Ui->Active == 0)
        {
                Ui->Active = Id;
                Ui->Input.MousePressed[0] = false;
        }
        if (Ui->Input.MouseReleased[0] && Ui->Active == Id)
        {
                Ui->Active = 0;
                if (Over)
                {
                        return true;
                }
        }
        return false;
}

// Widgets

Bool EditorUi_ButtonEx(EditorUi* Ui, EditorRect Rect, STR Label, U32 Icon, EditorColor Background, EditorColor TextColor)
{
        U32 Id = EditorUiId(Ui, Label ? Label : "Button", (U32)(UPointer)(USize)(Rect.X * 31.0f + Rect.Y * 7.0f));
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Pressed = Ui->Active == Id;
        Bool Clicked = EditorUiClick(Ui, Rect, Id);
        EditorColor Fill = Pressed ? Ui->Theme.ButtonActive : (Hover ? Ui->Theme.ButtonHover : Background);

        EditorUi_Rect(Ui, Rect, Fill);
        EditorUi_RectOutline(Ui, Rect, Hover ? Ui->Theme.BorderStrong : Ui->Theme.Border, 1.0f);
        if (Label != NULL)
        {
                F32 TextWidth = EditorUi_TextWidth(Ui, Label, Ui->Fonts.Heading);
                F32 IconSpace = Icon ? 18.0f : 0.0f;
                F32 Total = TextWidth + IconSpace;
                F32 X = Rect.X + (Rect.Width - Total) * 0.5f;

                if (Icon)
                {
                        EditorUi_Icon(Ui, X, Rect.Y + (Rect.Height - 15.0f) * 0.5f, 15.0f, Icon, TextColor);
                        X += IconSpace;
                }
                EditorUi_Text(Ui, X, Rect.Y + (Rect.Height - 13.0f) * 0.5f, Label, Ui->Fonts.Heading, TextColor);
        }
        else if (Icon)
        {
                EditorUi_Icon(Ui, Rect.X + (Rect.Width - 15.0f) * 0.5f, Rect.Y + (Rect.Height - 15.0f) * 0.5f, 15.0f, Icon, TextColor);
        }
        return Clicked;
}

Bool EditorUi_Button(EditorUi* Ui, EditorRect Rect, STR Label, U32 Icon)
{
        return EditorUi_ButtonEx(Ui, Rect, Label, Icon, Ui->Theme.Button, Ui->Theme.Text);
}

Bool EditorUi_IconButton(EditorUi* Ui, EditorRect Rect, U32 Icon, STR Tooltip)
{
        U32 Id = EditorUiId(Ui, Tooltip ? Tooltip : "Icon", (U32)(UPointer)(USize)(Rect.X * 131.0f + Rect.Y * 37.0f) ^ Icon);
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Pressed = Ui->Active == Id;
        Bool Clicked = EditorUiClick(Ui, Rect, Id);

        if (Hover && Tooltip != NULL && Tooltip[0] != '\0')
        {
                EditorUi_SetTooltip(Ui, Tooltip);
        }
        EditorUi_Rect(Ui, Rect, Pressed ? Ui->Theme.ButtonActive : (Hover ? Ui->Theme.ButtonHover : Ui->Theme.Button));
        if (Hover)
        {
                EditorUi_RectOutline(Ui, Rect, Ui->Theme.BorderStrong, 1.0f);
        }
        EditorUi_Icon(Ui, Rect.X + (Rect.Width - 15.0f) * 0.5f, Rect.Y + (Rect.Height - 15.0f) * 0.5f, 15.0f, Icon, Ui->Theme.Text);
        return Clicked;
}

Bool EditorUi_ToggleButton(EditorUi* Ui, EditorRect Rect, U32 Icon, STR Tooltip, Bool* Toggled)
{
        U32 Id = EditorUiId(Ui, Tooltip ? Tooltip : "Toggle", (U32)(UPointer)(USize)(Rect.X * 131.0f + Rect.Y * 37.0f) ^ Icon);
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Pressed = Ui->Active == Id;
        Bool Clicked = EditorUiClick(Ui, Rect, Id);

        if (Hover && Tooltip != NULL && Tooltip[0] != '\0')
        {
                EditorUi_SetTooltip(Ui, Tooltip);
        }
        if (Clicked)
        {
                *Toggled = *Toggled ? false : true;
        }
        if (*Toggled)
        {
                EditorUi_Rect(Ui, Rect, Ui->Theme.AccentDim);
                EditorUi_RectOutline(Ui, Rect, Ui->Theme.Accent, 1.0f);
        }
        else
        {
                EditorUi_Rect(Ui, Rect, Pressed ? Ui->Theme.ButtonActive : (Hover ? Ui->Theme.ButtonHover : Ui->Theme.Button));
                if (Hover)
                {
                        EditorUi_RectOutline(Ui, Rect, Ui->Theme.BorderStrong, 1.0f);
                }
        }
        EditorUi_Icon(Ui, Rect.X + (Rect.Width - 15.0f) * 0.5f, Rect.Y + (Rect.Height - 15.0f) * 0.5f, 15.0f, Icon,
                *Toggled ? Ui->Theme.Text : Ui->Theme.TextMuted);
        return Clicked;
}

Bool EditorUi_Tab(EditorUi* Ui, EditorRect Rect, STR Label, Bool Selected)
{
        U32 Id = EditorUiId(Ui, Label, (U32)(UPointer)(USize)(Rect.X * 131.0f + Rect.Y * 37.0f) ^ 0xA11CE);
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Clicked = EditorUiClick(Ui, Rect, Id);

        if (Selected)
        {
                EditorUi_Rect(Ui, Rect, Ui->Theme.Panel);
                EditorUi_HLine(Ui, Rect.X, Rect.Y + Rect.Height - 2.0f, Rect.Width, Ui->Theme.Accent);
        }
        else if (Hover)
        {
                EditorUi_Rect(Ui, Rect, Ui->Theme.RowHover);
        }
        EditorUi_Text(Ui, Rect.X + EDITOR_UI_TEXT_PAD, Rect.Y + (Rect.Height - 13.0f) * 0.5f, Label, Ui->Fonts.Heading,
                Selected ? Ui->Theme.Text : Ui->Theme.TextMuted);
        return Clicked;
}

Bool EditorUi_Checkbox(EditorUi* Ui, EditorRect Rect, STR Label, Bool* Value)
{
        U32 Id = EditorUiId(Ui, Label, (U32)(UPointer)(USize)(Rect.X * 131.0f + Rect.Y * 37.0f) ^ 0xC0DE);
        EditorRect Box;
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Clicked = EditorUiClick(Ui, Rect, Id);

        if (Clicked)
        {
                *Value = *Value ? false : true;
        }
        Box.X = Rect.X + 4.0f;
        Box.Y = Rect.Y + (Rect.Height - 14.0f) * 0.5f;
        Box.Width = 14.0f;
        Box.Height = 14.0f;
        EditorUi_Rect(Ui, Box, *Value ? Ui->Theme.Accent : Ui->Theme.Field);
        EditorUi_RectOutline(Ui, Box, *Value ? Ui->Theme.Accent : Ui->Theme.BorderStrong, 1.0f);
        if (*Value)
        {
                EditorUi_Icon(Ui, Box.X - 1.0f, Box.Y - 1.0f, 16.0f, EDITOR_ICON_CHECK, EDITOR_COLOR(0x0D1220, 0xFF));
        }
        EditorUi_Text(Ui, Box.X + Box.Width + 6.0f, Rect.Y + (Rect.Height - 13.0f) * 0.5f, Label, Ui->Fonts.Body,
                Hover ? Ui->Theme.Text : Ui->Theme.TextMuted);
        return Clicked;
}

Bool EditorUi_Slider(EditorUi* Ui, EditorRect Rect, STR Label, F32* Value, F32 Min, F32 Max)
{
        U32 Id = EditorUiId(Ui, Label, (U32)(UPointer)(USize)(Rect.X * 131.0f + Rect.Y * 37.0f) ^ 0x51D1);
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Changed = false;
        F32 Track;
        EditorRect TrackRect;
        EditorRect Knob;
        C8 Text[64];

        if (Ui->Input.MousePressed[0] && Hover && Ui->Active == 0)
        {
                Ui->Active = Id;
                Ui->Input.MousePressed[0] = false;
        }
        if (Ui->Active == Id && Ui->Input.MouseDown[0])
        {
                F32 T = (Ui->Input.MouseX - Rect.X - 6.0f) / (Rect.Width - 12.0f);

                if (T < 0.0f)
                {
                        T = 0.0f;
                }
                if (T > 1.0f)
                {
                        T = 1.0f;
                }
                *Value = Min + T * (Max - Min);
                Changed = true;
        }
        if (Ui->Input.MouseReleased[0] && Ui->Active == Id)
        {
                Ui->Active = 0;
        }
        Track = (*Value - Min) / (Max - Min);
        if (Track < 0.0f)
        {
                Track = 0.0f;
        }
        if (Track > 1.0f)
        {
                Track = 1.0f;
        }
        TrackRect = EditorRectShrink(Rect, 3.0f);
        EditorUi_Rect(Ui, TrackRect, Ui->Theme.Field);
        {
                EditorRect Bar = TrackRect;

                Bar.Width = 6.0f + (TrackRect.Width - 12.0f) * Track;
                Bar.Height = 3.0f;
                Bar.Y = TrackRect.Y + (TrackRect.Height - 3.0f) * 0.5f;
                EditorUi_Rect(Ui, Bar, Ui->Theme.Accent);
        }
        Knob.X = TrackRect.X + 3.0f + (TrackRect.Width - 12.0f) * Track;
        Knob.Y = TrackRect.Y + (TrackRect.Height - 11.0f) * 0.5f;
        Knob.Width = 11.0f;
        Knob.Height = 11.0f;
        EditorUi_Rect(Ui, Knob, Hover || Ui->Active == Id ? Ui->Theme.AccentHover : Ui->Theme.TextMuted);
        snprintf(Text, sizeof(Text), "%s %.3f", Label, *Value);
        EditorUi_Text(Ui, Rect.X + 10.0f, Rect.Y + (Rect.Height - 13.0f) * 0.5f, Text, Ui->Fonts.BodySmall, Ui->Theme.Text);
        return Changed;
}

Bool EditorUi_ColorEdit(EditorUi* Ui, EditorRect Rect, STR Label, F32 Color[3])
{
        Bool Changed = false;
        EditorRect Swatch;
        EditorRect Sliders;
        F32 Rows[3];

        Swatch = EditorRectCutLeft(&Rect, 30.0f);
        Swatch = EditorRectShrink(Swatch, 4.0f);
        EditorUi_Rect(Ui, Swatch, (EditorColor)((U32)(Color[0] * 255.0f) | ((U32)(Color[1] * 255.0f) << 8)
                | ((U32)(Color[2] * 255.0f) << 16) | 0xFF000000u));
        EditorUi_RectOutline(Ui, Swatch, Ui->Theme.SwatchBorder, 1.0f);
        Sliders = Rect;
        Rows[0] = Sliders.Y + 1.0f;
        Rows[1] = Rows[0] + EDITOR_UI_COMPACT_ROW;
        Rows[2] = Rows[1] + EDITOR_UI_COMPACT_ROW;
        {
                static const STR Names[3] = { "R", "G", "B" };
                F32* Channels[3] = { &Color[0], &Color[1], &Color[2] };
                U32 I;

                for (I = 0; I < 3; ++I)
                {
                        EditorRect Row;

                        Row.X = Sliders.X;
                        Row.Y = Rows[I];
                        Row.Width = Sliders.Width - 8.0f;
                        Row.Height = EDITOR_UI_COMPACT_ROW - 2.0f;
                        if (EditorUi_Slider(Ui, Row, Names[I], Channels[I], 0.0f, 1.0f))
                        {
                                Changed = true;
                        }
                }
        }
        (void)Label;
        return Changed;
}

/* UTF-8 helpers of the text input: step back / forward one codepoint. */

static U32 EditorTextBack(U32 Cursor, const C8* Buffer)
{
        U32 NewCursor = Cursor;

        while (NewCursor > 0 && (Buffer[NewCursor - 1] & 0xC0) == 0x80)
        {
                --NewCursor;
        }
        return NewCursor > 0 ? NewCursor - 1 : 0;
}

static U32 EditorTextForward(U32 Cursor, const C8* Buffer, U32 Capacity)
{
        U32 NewCursor = Cursor;

        if (NewCursor < Capacity && Buffer[NewCursor] != '\0')
        {
                ++NewCursor;
                while (NewCursor < Capacity && (Buffer[NewCursor] & 0xC0) == 0x80)
                {
                        ++NewCursor;
                }
        }
        return NewCursor;
}

static void EditorUtf8Encode(U32 Codepoint, C8* Out, U32* Length)
{
        if (Codepoint < 0x80)
        {
                Out[0] = (C8)Codepoint;
                *Length = 1;
        }
        else if (Codepoint < 0x800)
        {
                Out[0] = (C8)(0xC0 | (Codepoint >> 6));
                Out[1] = (C8)(0x80 | (Codepoint & 0x3F));
                *Length = 2;
        }
        else if (Codepoint < 0x10000)
        {
                Out[0] = (C8)(0xE0 | (Codepoint >> 12));
                Out[1] = (C8)(0x80 | ((Codepoint >> 6) & 0x3F));
                Out[2] = (C8)(0x80 | (Codepoint & 0x3F));
                *Length = 3;
        }
        else
        {
                Out[0] = (C8)(0xF0 | (Codepoint >> 18));
                Out[1] = (C8)(0x80 | ((Codepoint >> 12) & 0x3F));
                Out[2] = (C8)(0x80 | ((Codepoint >> 6) & 0x3F));
                Out[3] = (C8)(0x80 | (Codepoint & 0x3F));
                *Length = 4;
        }
}

Bool EditorUi_TextInput(EditorUi* Ui, EditorRect Rect, C8* Buffer, U32 Capacity)
{
        static U32 Cursor = 0; // one focused field at a time, its cursor persists
        static U32 FocusedBuffer = 0; // the buffer pointer the cursor belongs to
        U32 Id = (U32)(UPointer)(USize)Buffer;
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Changed = false;
        Bool Focused = Ui->Focused == Id;
        U32 Length = (U32)strlen(Buffer);

        if (Ui->Focused != 0 && Ui->Focused != Id)
        {
                Focused = false; // another field owns the keyboard
        }
        if (Ui->Input.MousePressed[0] && Hover && Ui->Active == 0)
        {
                Ui->Active = Id;
                Ui->Input.MousePressed[0] = false;
        }
        if (Ui->Input.MouseReleased[0] && Ui->Active == Id)
        {
                Ui->Active = 0;
                if (Hover)
                {
                        if (Ui->Focused != Id)
                        {
                                Ui->Focused = Id;
                                Cursor = Length;
                                FocusedBuffer = Id;
                        }
                        else
                        {
                                Ui->Focused = 0; // the second click releases the focus
                        }
                }
                else if (Focused)
                {
                        Ui->Focused = 0;
                }
        }
        if (Focused && FocusedBuffer == Id)
        {
                U32 I;

                if (Cursor > Length)
                {
                        Cursor = Length;
                }
                for (I = 0; I < Ui->Input.CharacterCount; ++I)
                {
                        U32 Codepoint = Ui->Input.Characters[I];
                        C8 Encoded[4];
                        U32 EncodedLength = 0;

                        if (Codepoint == '\r' || Codepoint == '\n' || Codepoint == '\t')
                        {
                                continue;
                        }
                        EditorUtf8Encode(Codepoint, Encoded, &EncodedLength);
                        if (Length + EncodedLength + 1 < Capacity)
                        {
                                memmove(Buffer + Cursor + EncodedLength, Buffer + Cursor, Length - Cursor + 1);
                                memcpy(Buffer + Cursor, Encoded, EncodedLength);
                                Cursor += EncodedLength;
                                Length += EncodedLength;
                                Changed = true;
                        }
                }
                if (Ui->Input.KeyPressed[0x08] && Cursor > 0) // Backspace
                {
                        U32 NewCursor = EditorTextBack(Cursor, Buffer);

                        memmove(Buffer + NewCursor, Buffer + Cursor, Length - Cursor + 1);
                        Length -= Cursor - NewCursor;
                        Cursor = NewCursor;
                        Changed = true;
                }
                if (Ui->Input.KeyPressed[0x2E] && Cursor < Length) // Delete
                {
                        U32 End = EditorTextForward(Cursor, Buffer, Capacity);

                        memmove(Buffer + Cursor, Buffer + End, Length - End + 1);
                        Length -= End - Cursor;
                        Changed = true;
                }
                if (Ui->Input.KeyPressed[0x25]) // Left
                {
                        Cursor = EditorTextBack(Cursor, Buffer);
                }
                if (Ui->Input.KeyPressed[0x27]) // Right
                {
                        Cursor = EditorTextForward(Cursor, Buffer, Capacity);
                }
                if (Ui->Input.KeyPressed[0x24]) // Home
                {
                        Cursor = 0;
                }
                if (Ui->Input.KeyPressed[0x23]) // End
                {
                        Cursor = Length;
                }
                if (Ui->Input.KeyPressed[0x0D] || Ui->Input.KeyPressed[0x1B]) // Enter, Esc
                {
                        Ui->Focused = 0;
                }
        }
        EditorUi_Rect(Ui, Rect, Focused ? Ui->Theme.FieldFocus : Ui->Theme.Field);
        EditorUi_RectOutline(Ui, Rect, Focused ? Ui->Theme.Accent : Ui->Theme.Border, 1.0f);
        if (Buffer[0] != '\0')
        {
                EditorUi_Text(Ui, Rect.X + EDITOR_UI_TEXT_PAD, Rect.Y + (Rect.Height - 13.0f) * 0.5f, Buffer, Ui->Fonts.Body, Ui->Theme.Text);
        }
        else
        {
                EditorUi_Text(Ui, Rect.X + EDITOR_UI_TEXT_PAD, Rect.Y + (Rect.Height - 13.0f) * 0.5f, "...", Ui->Fonts.Body, Ui->Theme.TextFaint);
        }
        if (Focused && ((Ui->Frame / 30) & 1) != 0)
        {
                EditorRect Caret = Rect;

                Caret.X += EDITOR_UI_TEXT_PAD;
                Caret.Y += 4.0f;
                Caret.Height = Rect.Height - 8.0f;
                Caret.Width = 1.5f;
                {
                        C8 Prefix[EDITOR_UI_MAX_TEXT];
                        U32 UpTo = Cursor < sizeof(Prefix) - 1 ? Cursor : (U32)sizeof(Prefix) - 1;

                        memcpy(Prefix, Buffer, UpTo);
                        Prefix[UpTo] = '\0';
                        Caret.X += Font_MeasureText(Ui->Fonts.Body, Prefix);
                }
                if (Caret.X < Rect.X + Rect.Width - 2.0f)
                {
                        EditorUi_Rect(Ui, Caret, Ui->Theme.Text);
                }
        }
        return Changed;
}

Bool EditorUi_Selectable(EditorUi* Ui, EditorRect Rect, STR Label, U32 Icon, EditorColor Swatch, Bool Selected)
{
        U32 Id = EditorUiId(Ui, Label, (U32)(UPointer)(USize)Rect.X ^ (U32)Rect.Y);
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Clicked = EditorUiClick(Ui, Rect, Id);

        if (Selected)
        {
                EditorUi_Rect(Ui, Rect, Ui->Theme.RowSelected);
                EditorUi_VLine(Ui, Rect.X, Rect.Y, Rect.Height, Ui->Theme.Accent);
        }
        else if (Hover)
        {
                EditorUi_Rect(Ui, Rect, Ui->Theme.RowHover);
        }
        if (Swatch != 0)
        {
                EditorRect Box = EditorRectShrink(Rect, 3.0f);

                Box.Width = Box.Height;
                EditorUi_Rect(Ui, Box, Swatch);
                EditorUi_RectOutline(Ui, Box, Ui->Theme.SwatchBorder, 1.0f);
                Rect = EditorRectCutLeft(&Rect, Rect.Height);
        }
        if (Icon)
        {
                EditorUi_Icon(Ui, Rect.X + 6.0f, Rect.Y + (Rect.Height - 15.0f) * 0.5f, 15.0f, Icon,
                        Selected ? Ui->Theme.Accent : Ui->Theme.TextMuted);
                Rect = EditorRectCutLeft(&Rect, 24.0f);
        }
        EditorUi_TextClipped(Ui, Rect, Label, Ui->Fonts.Body, Selected ? Ui->Theme.Text : Ui->Theme.TextMuted);
        return Clicked;
}

Bool EditorUi_Combo(EditorUi* Ui, EditorRect Rect, U32* Index, const STR* Items, U32 Count)
{
        U32 Id = EditorUiId(Ui, Items && *Index < Count ? Items[*Index] : "Combo", (U32)(UPointer)(USize)(Rect.X * 131.0f + Rect.Y * 37.0f) ^ 0xC0B0);
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Open = Ui->DropdownOpen && Ui->DropdownActive == Id;
        Bool Clicked = false;

        if (Ui->Input.MousePressed[0] && Ui->DropdownOpen && !Open)
        {
                Ui->DropdownOpen = false; // a click outside closes any open list
                Ui->Input.MousePressed[0] = false;
        }
        if (!Ui->DropdownOpen && Ui->Input.MousePressed[0] && Hover && Ui->Active == 0)
        {
                Ui->Active = Id;
                Ui->Input.MousePressed[0] = false;
        }
        if (Ui->Input.MouseReleased[0] && Ui->Active == Id)
        {
                Ui->Active = 0;
                if (Hover)
                {
                        if (!Ui->DropdownOpen)
                        {
                                Ui->DropdownOpen = true;
                                Ui->DropdownActive = Id;
                        }
                        else
                        {
                                Ui->DropdownOpen = false;
                        }
                }
        }
        if (Open)
        {
                // the items list: input here, drawing happens in the flush
                EditorRect List = Rect;
                U32 I;

                List.Y += Rect.Height + 2.0f;
                List.Height = EDITOR_UI_ROW_HEIGHT * (F32)Count + 4.0f;
                Ui->DropdownBounds = List;
                Ui->DropdownItems = Items;
                Ui->DropdownCount = Count;
                Ui->DropdownSelected = *Index;
                for (I = 0; I < Count; ++I)
                {
                        EditorRect Row;

                        Row.X = List.X;
                        Row.Y = List.Y + 2.0f + EDITOR_UI_ROW_HEIGHT * (F32)I;
                        Row.Width = List.Width;
                        Row.Height = EDITOR_UI_ROW_HEIGHT;
                        if (Ui->Input.MousePressed[0] && EditorRectContains(Row, Ui->Input.MouseX, Ui->Input.MouseY))
                        {
                                *Index = I;
                                Ui->DropdownOpen = false;
                                Ui->Input.MousePressed[0] = false;
                                Clicked = true;
                        }
                }
        }
        EditorUi_Rect(Ui, Rect, Ui->Theme.Field);
        EditorUi_RectOutline(Ui, Rect, Open ? Ui->Theme.Accent : (Hover ? Ui->Theme.BorderStrong : Ui->Theme.Border), 1.0f);
        if (Index != NULL && Items != NULL && *Index < Count)
        {
                EditorUi_TextClipped(Ui, Rect, Items[*Index], Ui->Fonts.Body, Ui->Theme.Text);
        }
        EditorUi_Icon(Ui, Rect.X + Rect.Width - 18.0f, Rect.Y + (Rect.Height - 15.0f) * 0.5f, 15.0f,
                Open ? EDITOR_ICON_CHEVRONUP : EDITOR_ICON_CHEVRONDOWN, Ui->Theme.TextMuted);
        return Clicked;
}

Bool EditorUi_Header(EditorUi* Ui, EditorRect Rect, STR Label, U32 Icon, Bool* Open)
{
        U32 Id = EditorUiId(Ui, Label, (U32)(UPointer)(USize)(Rect.X * 131.0f + Rect.Y * 37.0f) ^ 0x8EA);
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Clicked = EditorUiClick(Ui, Rect, Id);

        if (Clicked)
        {
                *Open = *Open ? false : true;
        }
        EditorUi_Rect(Ui, Rect, Ui->Theme.PanelRaised);
        EditorUi_Icon(Ui, Rect.X + 6.0f, Rect.Y + (Rect.Height - 15.0f) * 0.5f, 15.0f,
                *Open ? EDITOR_ICON_CHEVRONDOWN : EDITOR_ICON_CHEVRONRIGHT, Ui->Theme.TextMuted);
        if (Icon)
        {
                EditorUi_Icon(Ui, Rect.X + 24.0f, Rect.Y + (Rect.Height - 15.0f) * 0.5f, 15.0f, Icon, Ui->Theme.Accent);
        }
        EditorUi_Text(Ui, Rect.X + (Icon ? 44.0f : 26.0f), Rect.Y + (Rect.Height - 13.0f) * 0.5f, Label, Ui->Fonts.Heading,
                Hover ? Ui->Theme.Text : Ui->Theme.TextMuted);
        return Clicked;
}

F32 EditorUi_Scrollbar(EditorUi* Ui, EditorRect Rect, F32 Scroll, F32 ContentHeight)
{
        F32 MaxScroll = ContentHeight - Rect.Height;
        F32 Thumb;
        F32 ThumbSize;
        U32 Id = 0x5C4011;

        if (MaxScroll <= 0.0f)
        {
                return Scroll;
        }
        if (Scroll > MaxScroll)
        {
                Scroll = MaxScroll;
        }
        if (Scroll < 0.0f)
        {
                Scroll = 0.0f;
        }
        ThumbSize = Rect.Height * (Rect.Height / ContentHeight);
        if (ThumbSize < 24.0f)
        {
                ThumbSize = 24.0f;
        }
        Thumb = Rect.Y + Scroll / MaxScroll * (Rect.Height - ThumbSize);
        if (Ui->Input.MousePressed[0] && EditorRectContains(Rect, Ui->Input.MouseX, Ui->Input.MouseY) && Ui->Active == 0)
        {
                Ui->Active = Id;
                Ui->Input.MousePressed[0] = false;
        }
        if (Ui->Active == Id && Ui->Input.MouseDown[0])
        {
                F32 T = (Ui->Input.MouseY - Rect.Y - ThumbSize * 0.5f) / (Rect.Height - ThumbSize);

                if (T < 0.0f)
                {
                        T = 0.0f;
                }
                if (T > 1.0f)
                {
                        T = 1.0f;
                }
                Scroll = T * MaxScroll;
        }
        if (Ui->Input.MouseReleased[0] && Ui->Active == Id)
        {
                Ui->Active = 0;
        }
        {
                EditorRect ThumbRect;

                ThumbRect.X = Rect.X + 2.0f;
                ThumbRect.Y = Thumb;
                ThumbRect.Width = Rect.Width - 4.0f;
                ThumbRect.Height = ThumbSize;
                EditorUi_Rect(Ui, ThumbRect, Ui->Active == Id || EditorRectContains(ThumbRect, Ui->Input.MouseX, Ui->Input.MouseY)
                        ? Ui->Theme.ScrollBarHover : Ui->Theme.ScrollBar);
        }
        return Scroll;
}

F32 EditorUi_BeginScroll(EditorUi* Ui, EditorRect Bounds, F32* Scroll, F32 ContentHeight)
{
        F32 MaxScroll = ContentHeight - Bounds.Height;

        if (MaxScroll < 0.0f)
        {
                MaxScroll = 0.0f;
        }
        if (EditorRectContains(Bounds, Ui->Input.MouseX, Ui->Input.MouseY) && Ui->Input.Wheel != 0.0f)
        {
                *Scroll -= Ui->Input.Wheel * 40.0f;
                Ui->Input.Wheel = 0.0f;
        }
        if (*Scroll > MaxScroll)
        {
                *Scroll = MaxScroll;
        }
        if (*Scroll < 0.0f)
        {
                *Scroll = 0.0f;
        }
        if (Ui->ClipDepth < 8)
        {
                Ui->ClipStack[Ui->ClipDepth] = Ui->Clip;
                ++Ui->ClipDepth;
        }
        Ui->Clip = Bounds;
        if (MaxScroll > 0.0f)
        {
                EditorRect Bar = Bounds;

                Bar.X = Bounds.X + Bounds.Width - EDITOR_UI_SCROLL_WIDTH;
                Bar.Width = EDITOR_UI_SCROLL_WIDTH;
                *Scroll = EditorUi_Scrollbar(Ui, Bar, *Scroll, ContentHeight);
        }
        return *Scroll;
}

void EditorUi_EndScroll(EditorUi* Ui)
{
        if (Ui->ClipDepth > 0)
        {
                --Ui->ClipDepth;
                Ui->Clip = Ui->ClipStack[Ui->ClipDepth];
        }
}

void EditorUi_SetTooltip(EditorUi* Ui, STR Text)
{
        if (Text != NULL)
        {
                snprintf(Ui->Tooltip, sizeof(Ui->Tooltip), "%s", Text);
                Ui->TooltipX = Ui->Input.MouseX;
                Ui->TooltipY = Ui->Input.MouseY;
        }
}
