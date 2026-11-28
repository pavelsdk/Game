/*
        EditorUI.c - the immediate mode UI of the editor: theme, fonts, the
        layered quad lists (solids, images, text, icons), the widget set and
        the overlay flush that pushes the layers into the renderer.
*/

#include "EditorUI.h"
#include "EditorFontData.h"
#include "EditorIcons.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

// Glyph ranges of the embedded fonts. Poppins covers Latin, Latin Extended-A
// (Czech and friends) and the common typography; the icon font bakes one
// range per icon codepoint cluster.
static const FontGlyphRange EditorPoppinsRanges[] =
{
        { 0x20, 0x7E }, { 0xA0, 0xFF }, { 0x100, 0x17F }, { 0x2013, 0x2014 },
        { 0x2018, 0x2019 }, { 0x201C, 0x201D }, { 0x2026, 0x2026 }, { 0x20AC, 0x20AC },
        { 0x2122, 0x2122 }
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

// The flush grouping tables (realloc growth like the quad lists, freed by
// EditorUi_Shutdown): one group per distinct texture and clip of a partition.
typedef struct EditorUiFlushGroup
{
        RendererTexture* Texture;
        EditorRect Clip;
        U32 First; // first quad of the group in the emit order
        U32 Count;
} EditorUiFlushGroup;

static EditorUiFlushGroup* FlushGroups;
static U32 FlushGroupCount;
static U32 FlushGroupCapacity;
static U32* FlushOrder;
static U32 FlushOrderCapacity;

Bool EditorUi_Initialize(EditorUi* Ui)
{
        MemoryGpParams GpParams;

        memset(Ui, 0, sizeof(*Ui));
        memset(&GpParams, 0, sizeof(GpParams));
        GpParams.Name = "editorui clipboard";
        Ui->ClipboardGp = MemoryGp_Create(&GpParams); // the text input pastes through it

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
        Ui->Fonts.IconsHero = Font_LoadMemory(EditorFontRemixIcon, (ISize)EditorFontRemixIconSize,
                40.0f, EditorIconRanges, (U32)(sizeof(EditorIconRanges) / sizeof(EditorIconRanges[0])));
        return Ui->Fonts.Body != NULL && Ui->Fonts.BodySmall != NULL && Ui->Fonts.Heading != NULL
                && Ui->Fonts.Icons != NULL && Ui->Fonts.IconsLarge != NULL && Ui->Fonts.IconsHero != NULL;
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
        if (Ui->Fonts.IconsHero)
        {
                Font_Destroy(Ui->Fonts.IconsHero);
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
        if (FlushGroups)
        {
                free(FlushGroups);
                FlushGroups = NULL;
        }
        if (FlushOrder)
        {
                free(FlushOrder);
                FlushOrder = NULL;
        }
        FlushGroupCount = 0;
        FlushGroupCapacity = 0;
        FlushOrderCapacity = 0;
        if (Ui->ClipboardGp != NULL)
        {
                MemoryGp_Destroy(Ui->ClipboardGp);
                Ui->ClipboardGp = NULL;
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
        Quad->Color = Color; // display-space bytes; the Ui shader linearizes them for the sRGB attachment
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
                        // the edges come from the events, not from the polled
                        // state: a press and release between two frames is a
                        // complete click, not a lost one
                        if (Event->Key >= 0x01 && Event->Key <= 0x03)
                        {
                                Ui->Input.MouseDown[Event->Key - 1] = true;
                                Ui->Input.MousePressed[Event->Key - 1] = true;
                        }
                        break;
                case UiEventMouseUp:
                        if (Event->Key >= 0x01 && Event->Key <= 0x03)
                        {
                                Ui->Input.MouseDown[Event->Key - 1] = false;
                                Ui->Input.MouseReleased[Event->Key - 1] = true;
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
                case UiEventKeyDown:
                        if (Event->Key < 256)
                        {
                                Ui->Input.KeyDown[Event->Key] = true;
                                Ui->Input.KeyPressed[Event->Key] = true; // autorepeats included: held Backspace and arrows keep editing
                        }
                        break;
                case UiEventKeyUp:
                        if (Event->Key < 256)
                        {
                                Ui->Input.KeyDown[Event->Key] = false;
                        }
                        break;
                case UiEventWindowBlur:
                        // a lost window also ends every drag and every hold: the
                        // up events never arrive
                        memset(Ui->Input.MouseDown, 0, sizeof(Ui->Input.MouseDown));
                        memset(Ui->Input.MousePressed, 0, sizeof(Ui->Input.MousePressed));
                        memset(Ui->Input.MouseReleased, 0, sizeof(Ui->Input.MouseReleased));
                        memset(Ui->Input.MouseDouble, 0, sizeof(Ui->Input.MouseDouble));
                        memset(Ui->Input.KeyDown, 0, sizeof(Ui->Input.KeyDown));
                        memset(Ui->Input.KeyPressed, 0, sizeof(Ui->Input.KeyPressed));
                        Ui->Input.CharacterCount = 0;
                        Ui->Input.Wheel = 0.0f;
                        Ui->Active = 0;
                        Ui->Focused = 0;
                        Ui->DropdownOpen = false;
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
        // the polled state only reconciles what is held right now (a focus
        // loss, a missed up); the edges above survive a whole frame gap
        for (I = 0; I < 256; ++I)
        {
                Ui->Input.KeyDown[I] = Ui_IsKeyDown(I) != false;
        }
        for (I = 0; I < 3; ++I)
        {
                Ui->Input.MouseDown[I] = Ui_IsMouseDown(0x01 + I) != false;
        }
        Ui->Input.MouseDX = Ui->Input.MouseX - Ui->Input.PrevMouseX;
        Ui->Input.MouseDY = Ui->Input.MouseY - Ui->Input.PrevMouseY;
        Ui->Input.PrevMouseX = Ui->Input.MouseX;
        Ui->Input.PrevMouseY = Ui->Input.MouseY;
        if (Ui->Input.MousePressed[0])
        {
                Ui->Focused = 0; // a press anywhere unfocuses the field; the field's own click refocuses it on release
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
        Ui->IdDepth = 0;
        if (Ui->DropdownOpen && (Ui->Input.KeyPressed[0x1B] || Ui->Input.KeyPressed[0x0D]))
        {
                Ui->DropdownOpen = false; // Esc or Enter closes without picking
                Ui->Focused = 0; // the open list owns the keyboard, the field must not eat Enter
        }
}

// The flush: the dropdown and tooltip draw last, then the four layers go to
// the overlay in order (solids, images, text, icons), each merged into
// consecutive runs of the same texture and clip.

/* The overlay split: the dropdown and tooltip quads are pushed after the
 * frame content, and the frame layers render first so the popups cover the
 * panels (the old single pass interleaved them by layer and left the popup
 * boxes under the panel text). Each part groups its quads by texture and clip
 * in first-appearance order: the renderer merges only consecutive calls of
 * one key and its batch table is a fixed budget, so a list whose rows
 * alternate two fonts must not cost two batches per row. */

static Bool EditorUiFlushPushGroup(RendererTexture* Texture, EditorRect Clip)
{
        if (FlushGroupCount == FlushGroupCapacity)
        {
                U32 NewCapacity = FlushGroupCapacity ? FlushGroupCapacity * 2 : 32;
                EditorUiFlushGroup* NewGroups = (EditorUiFlushGroup*)realloc(FlushGroups, (USize)NewCapacity * sizeof(EditorUiFlushGroup));

                if (NewGroups == NULL)
                {
                        return false;
                }
                FlushGroups = NewGroups;
                FlushGroupCapacity = NewCapacity;
        }
        FlushGroups[FlushGroupCount].Texture = Texture;
        FlushGroups[FlushGroupCount].Clip = Clip;
        FlushGroups[FlushGroupCount].First = 0;
        FlushGroups[FlushGroupCount].Count = 0;
        ++FlushGroupCount;
        return true;
}

static Bool EditorUiFlushReserveOrder(U32 Count)
{
        while (FlushOrderCapacity < Count)
        {
                U32 NewCapacity = FlushOrderCapacity ? FlushOrderCapacity * 2 : 512;
                U32* NewOrder = (U32*)realloc(FlushOrder, (USize)NewCapacity * sizeof(U32));

                if (NewOrder == NULL)
                {
                        return false;
                }
                FlushOrder = NewOrder;
                FlushOrderCapacity = NewCapacity;
        }
        return true;
}

static U32 EditorUiFlushFindGroup(EditorQuad* Layer, U32 I)
{
        U32 G;

        for (G = 0; G < FlushGroupCount; ++G)
        {
                if (FlushGroups[G].Texture == Layer[I].Texture
                        && FlushGroups[G].Clip.X == Layer[I].Clip.X && FlushGroups[G].Clip.Y == Layer[I].Clip.Y
                        && FlushGroups[G].Clip.Width == Layer[I].Clip.Width && FlushGroups[G].Clip.Height == Layer[I].Clip.Height)
                {
                        return G;
                }
        }
        return FlushGroupCount;
}

/* Emit one partition of one layer: a stable partition by texture and clip,
 * every group's quads contiguous in FlushOrder (in draw order), then each
 * group pushed in chunks of 256 quads; the renderer merges the consecutive
 * chunks of one group into a single batch and rebases their indices. */
static void EditorUiFlushPartition(RendererOutput* Output, RendererUiVertex* Vertices, U32* Indices, EditorQuad* Layer, U32 First, U32 Count)
{
        RendererUiRect RendererClip;
        U32 I;
        U32 G;

        FlushGroupCount = 0;
        if (Count == 0)
        {
                return;
        }
        // pass 1: count the quads of every (texture, clip) group
        for (I = First; I < First + Count; ++I)
        {
                if (Layer[I].Clip.Width <= 0.0f || Layer[I].Clip.Height <= 0.0f)
                {
                        continue; // a degenerate region (an intersected scroll area) clips its quads away
                }
                G = EditorUiFlushFindGroup(Layer, I);
                if (G == FlushGroupCount && !EditorUiFlushPushGroup(Layer[I].Texture, Layer[I].Clip))
                {
                        continue; // the group table cannot grow: the quad is dropped
                }
                ++FlushGroups[G].Count;
        }
        // pass 2: prefix sums give every group its contiguous slice of FlushOrder
        {
                U32 Offset = 0;

                for (G = 0; G < FlushGroupCount; ++G)
                {
                        FlushGroups[G].First = Offset;
                        Offset += FlushGroups[G].Count;
                        FlushGroups[G].Count = 0; // reused as the slice fill cursor
                }
        }
        // pass 3: scatter the quads into their group's slice, keeping draw order
        if (!EditorUiFlushReserveOrder(Count))
        {
                return; // the order cannot grow: the partition is dropped
        }
        for (I = First; I < First + Count; ++I)
        {
                G = EditorUiFlushFindGroup(Layer, I);
                if (G == FlushGroupCount)
                {
                        continue; // dropped in pass 1
                }
                FlushOrder[FlushGroups[G].First + FlushGroups[G].Count] = I;
                ++FlushGroups[G].Count;
        }
        // pass 4: emit the groups, each in chunks of 256 quads
        for (G = 0; G < FlushGroupCount; ++G)
        {
                RendererTexture* Texture = FlushGroups[G].Texture;
                EditorRect Clip = FlushGroups[G].Clip;
                U32 Done = 0;

                RendererClip.X = (I32)Clip.X;
                RendererClip.Y = (I32)Clip.Y;
                RendererClip.Width = (I32)Clip.Width;
                RendererClip.Height = (I32)Clip.Height;
                while (Done < FlushGroups[G].Count)
                {
                        U32 Quads = FlushGroups[G].Count - Done;
                        U32 Q;

                        if (Quads > 256)
                        {
                                Quads = 256;
                        }
                        for (Q = 0; Q < Quads; ++Q)
                        {
                                const EditorQuad* Quad = &Layer[FlushOrder[FlushGroups[G].First + Done + Q]];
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
                        RendererOutput_DrawUiQuads(Output, Vertices, Quads * 4, Indices, Quads * 6, Texture, RendererClip);
                        Done += Quads;
                }
        }
}

void EditorUi_Flush(EditorUi* Ui, RendererOutput* Output)
{
        RendererUiVertex Vertices[256 * 4];
        U32 Indices[256 * 6];
        EditorQuad* Layers[4];
        U32 Counts[4];
        U32 Overlay[4]; // first overlay quad of each layer (the dropdown and the tooltip)
        U32 L;

        Overlay[0] = Ui->SolidCount;
        Overlay[1] = Ui->ImageCount;
        Overlay[2] = Ui->TextCount;
        Overlay[3] = Ui->IconCount;
        if (Ui->DropdownOpen && Ui->DropdownItems != NULL)
        {
                EditorRect Bounds = Ui->DropdownBounds;
                U32 I;

                EditorUi_Rect(Ui, Bounds, Ui->Theme.PanelOverlay);
                EditorUi_RectOutline(Ui, Bounds, Ui->Theme.BorderStrong, 1.0f);
                if (Ui->DropdownCount * EDITOR_UI_ROW_HEIGHT + 4.0f > Bounds.Height)
                {
                        Bounds.Height = EDITOR_UI_ROW_HEIGHT * (F32)Ui->DropdownCount + 4.0f; // never clip the last row
                }
                for (I = 0; I < Ui->DropdownCount; ++I)
                {
                        EditorRect Row = Bounds;

                        Row.Y += 2.0f + EDITOR_UI_ROW_HEIGHT * (F32)I; // matches the widget's hit rows
                        Row.Height = EDITOR_UI_ROW_HEIGHT;
                        if (I == Ui->DropdownSelected)
                        {
                                Row = EditorRectShrink(Row, 2.0f);
                                EditorUi_Rect(Ui, Row, Ui->Theme.RowSelected);
                        }
                        EditorUi_Text(Ui, Row.X + EDITOR_UI_TEXT_PAD, EditorUi_TextY(Row, Ui->Fonts.Body), Ui->DropdownItems[I], Ui->Fonts.Body, Ui->Theme.Text);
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
                if (Box.Y + 22.0f > Ui->Height)
                {
                        Box.Y = Ui->Height - 22.0f; // keep the tooltip on screen near the bottom edge
                }
                Box.Width = Width;
                Box.Height = 22.0f;
                EditorUi_Rect(Ui, Box, Ui->Theme.PanelOverlay);
                EditorUi_RectOutline(Ui, Box, Ui->Theme.BorderStrong, 1.0f);
                EditorUi_Text(Ui, Box.X + EDITOR_UI_TEXT_PAD, EditorUi_TextY(Box, Ui->Fonts.Body), Ui->Tooltip, Ui->Fonts.Body, Ui->Theme.Text);
        }

        Layers[0] = Ui->Solids;
        Counts[0] = Ui->SolidCount;
        Layers[1] = Ui->Images;
        Counts[1] = Ui->ImageCount;
        Layers[2] = Ui->Texts;
        Counts[2] = Ui->TextCount;
        Layers[3] = Ui->Icons;
        Counts[3] = Ui->IconCount;
        // the frame content first, layer by layer, grouped by texture and clip
        for (L = 0; L < 4; ++L)
        {
                EditorUiFlushPartition(Output, Vertices, Indices, Layers[L], 0, Overlay[L]);
        }
        // the dropdown and tooltip follow over everything: their boxes (the
        // solids partition) before their texts, like the layer order above
        for (L = 0; L < 4; ++L)
        {
                EditorUiFlushPartition(Output, Vertices, Indices, Layers[L], Overlay[L], Counts[L] - Overlay[L]);
        }
        // the input edges live exactly one frame: anything unconsumed dies here
        Ui->Input.Wheel = 0.0f;
        Ui->Input.CharacterCount = 0;
        memset(Ui->Input.MousePressed, 0, sizeof(Ui->Input.MousePressed));
        memset(Ui->Input.MouseReleased, 0, sizeof(Ui->Input.MouseReleased));
        memset(Ui->Input.MouseDouble, 0, sizeof(Ui->Input.MouseDouble));
        memset(Ui->Input.KeyPressed, 0, sizeof(Ui->Input.KeyPressed));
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
        U32 I;

        while (Cursor != NULL && *Cursor != '\0')
        {
                Hash = (Hash ^ (U32)(unsigned char)*Cursor) * 16777619u;
                ++Cursor;
        }
        Hash = (Hash ^ Seed) * 16777619u;
        for (I = 0; I < Ui->IdDepth; ++I)
        {
                Hash = (Hash ^ Ui->IdStack[I]) * 16777619u; // the enclosing scope: list rows with equal labels stay distinct
        }
        if (Hash == 0)
        {
                Hash = 1;
        }
        return Hash;
}

void EditorUi_PushId(EditorUi* Ui, U32 Seed)
{
        if (Ui->IdDepth < 16)
        {
                Ui->IdStack[Ui->IdDepth] = Seed;
        }
        ++Ui->IdDepth;
}

void EditorUi_PopId(EditorUi* Ui)
{
        if (Ui->IdDepth > 0)
        {
                --Ui->IdDepth;
        }
}

// Drawing

/* Pack a swatch color for display from linear 0..1 channels: the sRGB
 * encoding of the value, which the Ui shader linearizes on the way to the
 * sRGB attachment, so the swatch lands back on what a color picker should
 * show. */
U32 EditorUi_SwatchColor(const F32 Linear[3])
{
        U32 Channels[3];
        U32 I;

        for (I = 0; I < 3; ++I)
        {
                F32 C = Linear[I] < 0.0f ? 0.0f : (Linear[I] > 1.0f ? 1.0f : Linear[I]);
                F32 Srgb = C <= 0.0031308f ? C * 12.92f : 1.055f * powf(C, 1.0f / 2.4f) - 0.055f;

                Channels[I] = (U32)(Srgb * 255.0f + 0.5f);
                if (Channels[I] > 255u)
                {
                        Channels[I] = 255u;
                }
        }
        return Channels[0] | (Channels[1] << 8) | (Channels[2] << 16) | 0xFF000000u;
}

void EditorUi_Rect(EditorUi* Ui, EditorRect Rect, EditorColor Color)
{
        EditorUiQuad(&Ui->Solids, &Ui->SolidCount, &Ui->SolidCapacity, Rect.X, Rect.Y, Rect.Width, Rect.Height, Ui->Clip, 0.0f, 0.0f, 0.0f, 0.0f, Color, NULL);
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

/* UTF-8 stepping helpers: one codepoint back / forward in a buffer. */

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

/* Top Y of a vertically centered text line: the real line height of the
 * loaded font, not a hardcoded glyph size (Poppins spans about 1.4 em, so
 * a 13 px em sits in an 18 px line). */
F32 EditorUi_TextY(EditorRect Bounds, const Font* FontData)
{
        F32 Line = Font_GetLineHeight(FontData);

        return Bounds.Y + (Bounds.Height - Line) * 0.5f;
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

        EditorUi_Text(Ui, Bounds.X + Bounds.Width - Width - EDITOR_UI_TEXT_PAD, EditorUi_TextY(Bounds, FontData), Text, FontData, Color);
}

void EditorUi_TextClipped(EditorUi* Ui, EditorRect Bounds, STR Text, Font* FontData, EditorColor Color)
{
        C8 Truncated[EDITOR_UI_MAX_TEXT];
        F32 Ellipsis = Font_MeasureText(FontData, "\xE2\x80\xA6"); // ...
        F32 Available = Bounds.Width - EDITOR_UI_TEXT_PAD - 2.0f; // the left pad plus a right breath
        F32 Width = Font_MeasureText(FontData, Text);
        const C8* Cursor = Text;
        U32 Written = 0;

        if (Width <= Available)
        {
                EditorUi_Text(Ui, Bounds.X + EDITOR_UI_TEXT_PAD, EditorUi_TextY(Bounds, FontData), Text, FontData, Color);
                return;
        }
        while (*Cursor != '\0' && Written + 4 + 1 < sizeof(Truncated))
        {
                utf8_int32_t Codepoint = 0;
                const C8* Next;
                U32 Bytes;
                F32 Used;

                Next = (const C8*)utf8codepoint(Cursor, &Codepoint);
                Bytes = (U32)(Next - Cursor);
                memcpy(Truncated + Written, Cursor, Bytes);
                Truncated[Written + Bytes] = '\0';
                Used = Font_MeasureText(FontData, Truncated); // the prefix with this glyph, in pixels
                if (Used + Ellipsis > Available)
                {
                        Truncated[Written] = '\0'; // this glyph does not fit, the ellipsis always does
                        break;
                }
                Written += Bytes;
                Cursor = Next;
        }
        if (Written + 3 < sizeof(Truncated))
        {
                Truncated[Written] = '\0';
                EditorUi_Text(Ui, Bounds.X + EDITOR_UI_TEXT_PAD, EditorUi_TextY(Bounds, FontData), Truncated, FontData, Color);
                EditorUi_Text(Ui, Bounds.X + EDITOR_UI_TEXT_PAD + Font_MeasureText(FontData, Truncated), EditorUi_TextY(Bounds, FontData), "\xE2\x80\xA6", FontData, Color);
        }
}

void EditorUi_TextClippedTail(EditorUi* Ui, EditorRect Bounds, STR Text, Font* FontData, EditorColor Color)
{
        F32 Available = Bounds.Width - EDITOR_UI_TEXT_PAD - 2.0f;
        U32 Total;
        U32 Start;

        if (Text == NULL)
        {
                return;
        }
        Total = (U32)strlen(Text);
        if (Font_MeasureText(FontData, Text) <= Available)
        {
                EditorUi_Text(Ui, Bounds.X + EDITOR_UI_TEXT_PAD, EditorUi_TextY(Bounds, FontData), Text, FontData, Color);
                return;
        }
        // keep the tail: for paths the last component is the meaningful one
        Start = Total;
        while (Start > 0)
        {
                Start = EditorTextBack(Start, Text);
                if (Font_MeasureText(FontData, &Text[Start]) <= Available - 12.0f)
                {
                        break;
                }
        }
        EditorUi_Text(Ui, Bounds.X + EDITOR_UI_TEXT_PAD, EditorUi_TextY(Bounds, FontData), "\xE2\x80\xA6", FontData, Color);
        if (Start < Total)
        {
                EditorUi_Text(Ui, Bounds.X + EDITOR_UI_TEXT_PAD + 12.0f, EditorUi_TextY(Bounds, FontData), &Text[Start], FontData, Color);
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
                Font* FontData = Size >= 40.0f ? Ui->Fonts.IconsHero : (Size > 16.0f ? Ui->Fonts.IconsLarge : Ui->Fonts.Icons);
                F32 Glyph = Size >= 40.0f ? 40.0f : (Size > 16.0f ? 18.0f : 15.0f);
                F32 Offset = (Size - Glyph) * 0.5f; // center the glyph inside the requested box

                Sink.Ui = Ui;
                Sink.X = X + Offset;
                Sink.Y = Y + Offset;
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
        EditorUiQuad(&Ui->Images, &Ui->ImageCount, &Ui->ImageCapacity, Rect.X, Rect.Y, Rect.Width, Rect.Height, Ui->Clip, 0.0f, 0.0f, 1.0f, 1.0f, Tint, Texture);
}

F32 EditorUi_TextWidth(EditorUi* Ui, STR Text, Font* FontData)
{
        (void)Ui;
        return Font_MeasureText(FontData, Text);
}

// Widget core

/* The shared hit test: returns true when the widget owns the mouse this
 * frame (hover). The mouse must also sit inside the current clip region,
 * so rows scrolled out of a list (or under a popup) stop interacting.
 * Also marks the hot widget and blocks interaction while a dropdown is
 * open (only the dropdown owner keeps input). */

static Bool EditorUiHover(EditorUi* Ui, EditorRect Rect, U32 Id)
{
        Bool Over = EditorRectContains(Rect, Ui->Input.MouseX, Ui->Input.MouseY)
                && EditorRectContains(Ui->Clip, Ui->Input.MouseX, Ui->Input.MouseY);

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
        U32 Id = EditorUiId(Ui, Label ? Label : "Button", 0);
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
                EditorUi_Text(Ui, X, EditorUi_TextY(Rect, Ui->Fonts.Heading), Label, Ui->Fonts.Heading, TextColor);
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
        U32 Id = EditorUiId(Ui, Tooltip ? Tooltip : "Icon", Icon);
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
        U32 Id = EditorUiId(Ui, Tooltip ? Tooltip : "Toggle", Icon);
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
        U32 Id = EditorUiId(Ui, Label, 0xA11CE);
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
        EditorUi_Text(Ui, Rect.X + EDITOR_UI_TEXT_PAD, EditorUi_TextY(Rect, Ui->Fonts.Heading), Label, Ui->Fonts.Heading, Selected ? Ui->Theme.Text : Ui->Theme.TextMuted);
        return Clicked;
}

Bool EditorUi_Checkbox(EditorUi* Ui, EditorRect Rect, STR Label, Bool* Value)
{
        U32 Id = EditorUiId(Ui, Label, 0xC0DE);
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
        EditorUi_Text(Ui, Box.X + Box.Width + 6.0f, EditorUi_TextY(Rect, Ui->Fonts.Body), Label, Ui->Fonts.Body, Hover ? Ui->Theme.Text : Ui->Theme.TextMuted);
        return Clicked;
}

Bool EditorUi_Slider(EditorUi* Ui, EditorRect Rect, STR Label, F32* Value, F32 Min, F32 Max)
{
        U32 Id = EditorUiId(Ui, Label, 0x51D1);
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Changed = false;
        F32 Range = Max - Min;
        F32 Track = 0.0f;
        EditorRect TrackRect;
        EditorRect Knob;
        C8 Text[64];
        F32 TextWidth;

        if (Ui->Input.MousePressed[0] && Hover && Ui->Active == 0)
        {
                Ui->Active = Id;
                Ui->Input.MousePressed[0] = false;
        }
        if (Range > 0.0f)
        {
                if (Ui->Active == Id && Ui->Input.MouseDown[0] && Rect.Width > 12.0f)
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
                        *Value = Min + T * Range;
                        Changed = true;
                }
                Track = (*Value - Min) / Range; // the drawn bar follows the range; the stored value is never silently clamped
                if (Track < 0.0f)
                {
                        Track = 0.0f;
                }
                if (Track > 1.0f)
                {
                        Track = 1.0f;
                }
        }
        if (Ui->Input.MouseReleased[0] && Ui->Active == Id)
        {
                Ui->Active = 0;
        }
        TrackRect = EditorRectShrink(Rect, 3.0f);
        EditorUi_Rect(Ui, TrackRect, Ui->Theme.Field);
        snprintf(Text, sizeof(Text), "%s %.3f", Label ? Label : "", *Value);
        TextWidth = EditorUi_TextWidth(Ui, Text, Ui->Fonts.BodySmall);
        // the value sits at the right end, clear of the bar
        if (TextWidth > 0.0f && TrackRect.Width > TextWidth + 28.0f)
        {
                TrackRect.Width -= TextWidth + 8.0f;
        }
        if (TrackRect.Width > 16.0f)
        {
                EditorRect Bar = TrackRect;

                Bar.Width = 6.0f + (TrackRect.Width - 12.0f) * Track;
                Bar.Height = 3.0f;
                Bar.Y = TrackRect.Y + (TrackRect.Height - 3.0f) * 0.5f;
                EditorUi_Rect(Ui, Bar, Ui->Theme.Accent);
                Knob.X = TrackRect.X + 3.0f + (TrackRect.Width - 12.0f) * Track;
                Knob.Y = TrackRect.Y + (TrackRect.Height - 11.0f) * 0.5f;
                Knob.Width = 11.0f;
                Knob.Height = 11.0f;
                EditorUi_Rect(Ui, Knob, Hover || Ui->Active == Id ? Ui->Theme.AccentHover : Ui->Theme.TextMuted);
        }
        if (TextWidth > 0.0f && TextWidth + 6.0f < Rect.Width)
        {
                EditorUi_Text(Ui, Rect.X + Rect.Width - TextWidth - 6.0f, EditorUi_TextY(Rect, Ui->Fonts.BodySmall), Text, Ui->Fonts.BodySmall, Ui->Theme.Text);
        }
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
        EditorUi_Rect(Ui, Swatch, EditorUi_SwatchColor(Color));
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
                        Row.Width = Sliders.Width;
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
        U32 Id = EditorUiId(Ui, "field", (U32)(UPointer)(USize)Buffer ^ (U32)Capacity);
        Bool Hover = EditorUiHover(Ui, Rect, Id);
        Bool Changed = false;
        Bool Focused = Ui->Focused == Id;
        U32 Length = (U32)strlen(Buffer);
        U32 Skip = 0; // first visible byte: the text scrolls under the caret
        F32 SkipX = 0.0f; // its pixel width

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
                if (Ui->Input.KeyDown[0x11] && Ui->Input.KeyPressed[0x56]) // Ctrl+V pastes at the cursor
                {
                        C8* Pasted = NULL;

                        if (Ui_GetClipboardText(Ui->ClipboardGp, MemoryTagEngine, &Pasted) && Pasted != NULL)
                        {
                                U32 PasteLength = (U32)strlen(Pasted);
                                U32 Fit = PasteLength;

                                if (Fit > Capacity - 2)
                                {
                                        Fit = Capacity - 2;
                                }
                                if (Cursor + Fit < Capacity - 1 && Fit > 0)
                                {
                                        memmove(Buffer + Cursor + Fit, Buffer + Cursor, Length - Cursor + 1);
                                        memcpy(Buffer + Cursor, Pasted, Fit);
                                        Cursor += Fit;
                                        Length += Fit;
                                        Changed = true;
                                }
                                MemoryGp_Free(Ui->ClipboardGp, Pasted);
                        }
                }
                if (Ui->Input.KeyDown[0x11] && Ui->Input.KeyPressed[0x43]) // Ctrl+C copies the whole field
                {
                        Ui_SetClipboardText(Buffer);
                }
                if (Ui->Input.KeyDown[0x11] && Ui->Input.KeyPressed[0x58]) // Ctrl+X copies and clears
                {
                        Ui_SetClipboardText(Buffer);
                        Buffer[0] = '\0';
                        Cursor = 0;
                        Length = 0;
                        Changed = true;
                }
                if (Ui->Input.KeyPressed[0x0D] || Ui->Input.KeyPressed[0x1B]) // Enter, Esc
                {
                        Ui->Focused = 0;
                }
        }
        // long text scrolls under the caret: Skip names the first visible byte
        {
                U32 CaretPos = Focused ? Cursor : Length;
                C8 Scratch[EDITOR_UI_MAX_TEXT];
                U32 UpTo = CaretPos < sizeof(Scratch) - 1 ? CaretPos : (U32)sizeof(Scratch) - 1;
                F32 Visible = Rect.Width - EDITOR_UI_TEXT_PAD * 2;

                UpTo = UpTo < Length ? UpTo : Length;
                Skip = 0;
                while (Skip < UpTo)
                {
                        memcpy(Scratch, Buffer + Skip, UpTo - Skip);
                        Scratch[UpTo - Skip] = '\0';
                        if (Font_MeasureText(Ui->Fonts.Body, Scratch) <= Visible)
                        {
                                break;
                        }
                        Skip = EditorTextForward(Skip, Buffer, Capacity);
                }
                memcpy(Scratch, Buffer + Skip, UpTo - Skip);
                Scratch[UpTo - Skip] = '\0';
                SkipX = Font_MeasureText(Ui->Fonts.Body, Scratch);
        }
        EditorUi_Rect(Ui, Rect, Focused ? Ui->Theme.FieldFocus : Ui->Theme.Field);
        EditorUi_RectOutline(Ui, Rect, Focused ? Ui->Theme.Accent : Ui->Theme.Border, 1.0f);
        if (Buffer[0] != '\0')
        {
                EditorUi_Text(Ui, Rect.X + EDITOR_UI_TEXT_PAD + SkipX, EditorUi_TextY(Rect, Ui->Fonts.Body), Buffer + Skip, Ui->Fonts.Body, Ui->Theme.Text);
        }
        else
        {
                EditorUi_Text(Ui, Rect.X + EDITOR_UI_TEXT_PAD, EditorUi_TextY(Rect, Ui->Fonts.Body), "...", Ui->Fonts.Body, Ui->Theme.TextFaint);
        }
        if (Focused && ((Ui->Frame / 30) & 1) != 0)
        {
                EditorRect Caret = Rect;

                Caret.X += EDITOR_UI_TEXT_PAD + SkipX;
                Caret.Y = EditorUi_TextY(Rect, Ui->Fonts.Body);
                Caret.Height = Font_GetLineHeight(Ui->Fonts.Body);
                Caret.Width = 1.5f;
                if (Caret.X < Rect.X + Rect.Width - 2.0f)
                {
                        EditorUi_Rect(Ui, Caret, Ui->Theme.Text);
                }
        }
        return Changed;
}

Bool EditorUi_Selectable(EditorUi* Ui, EditorRect Rect, STR Label, U32 Icon, EditorColor Swatch, Bool Selected)
{
        U32 Id = EditorUiId(Ui, Label, 0);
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
                EditorUi_Icon(Ui, Rect.X + 6.0f, Rect.Y + (Rect.Height - 15.0f) * 0.5f, 15.0f, Icon, Selected ? Ui->Theme.Accent : Ui->Theme.TextMuted);
                Rect = EditorRectCutLeft(&Rect, 24.0f);
        }
        EditorUi_TextClipped(Ui, Rect, Label, Ui->Fonts.Body, Selected ? Ui->Theme.Text : Ui->Theme.TextMuted);
        return Clicked;
}

Bool EditorUi_Combo(EditorUi* Ui, EditorRect Rect, U32* Index, const STR* Items, U32 Count)
{
        U32 Id = EditorUiId(Ui, "Combo", 0xC0B0); // stable across selection changes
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
                if (List.Y + EDITOR_UI_ROW_HEIGHT * (F32)Count + 4.0f > Ui->Height)
                {
                        List.Y = Rect.Y - 2.0f - EDITOR_UI_ROW_HEIGHT * (F32)Count - 4.0f; // flip above the field
                        if (List.Y < 0.0f)
                        {
                                List.Y = 0.0f;
                        }
                }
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
        EditorUi_Icon(Ui, Rect.X + Rect.Width - 18.0f, Rect.Y + (Rect.Height - 15.0f) * 0.5f, 15.0f, Open ? EDITOR_ICON_CHEVRONUP : EDITOR_ICON_CHEVRONDOWN, Ui->Theme.TextMuted);
        return Clicked;
}

Bool EditorUi_Header(EditorUi* Ui, EditorRect Rect, STR Label, U32 Icon, Bool* Open)
{
        U32 Id = EditorUiId(Ui, Label, 0x8EA);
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
        EditorUi_Text(Ui, Rect.X + (Icon ? 44.0f : 26.0f), EditorUi_TextY(Rect, Ui->Fonts.Heading), Label, Ui->Fonts.Heading, Hover ? Ui->Theme.Text : Ui->Theme.TextMuted);
        return Clicked;
}

F32 EditorUi_Scrollbar(EditorUi* Ui, EditorRect Rect, F32 Scroll, F32 ContentHeight)
{
        F32 MaxScroll = ContentHeight - Rect.Height;
        F32 Thumb;
        F32 ThumbSize;
        U32 Id = EditorUiId(Ui, "scrollbar", (U32)(UPointer)(USize)(Rect.X * 131.0f + Rect.Y * 37.0f));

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
        F32 Right;
        F32 Bottom;
        EditorRect Clip;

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
        // the region clips against its parent, not instead of it: nested
        // regions intersect, a degenerate one clips everything away
        Clip.X = Bounds.X > Ui->Clip.X ? Bounds.X : Ui->Clip.X;
        Clip.Y = Bounds.Y > Ui->Clip.Y ? Bounds.Y : Ui->Clip.Y;
        Right = Bounds.X + Bounds.Width < Ui->Clip.X + Ui->Clip.Width ? Bounds.X + Bounds.Width : Ui->Clip.X + Ui->Clip.Width;
        Bottom = Bounds.Y + Bounds.Height < Ui->Clip.Y + Ui->Clip.Height ? Bounds.Y + Bounds.Height : Ui->Clip.Y + Ui->Clip.Height;
        Clip.Width = Right - Clip.X;
        Clip.Height = Bottom - Clip.Y;
        if (Clip.Width < 0.0f)
        {
                Clip.Width = 0.0f;
        }
        if (Clip.Height < 0.0f)
        {
                Clip.Height = 0.0f;
        }
        if (Ui->ClipDepth < 8)
        {
                Ui->ClipStack[Ui->ClipDepth] = Ui->Clip;
        }
        ++Ui->ClipDepth; // counted even past the stack so EndScroll stays balanced
        Ui->Clip = Clip;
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
                if (Ui->ClipDepth < 8)
                {
                        Ui->Clip = Ui->ClipStack[Ui->ClipDepth];
                }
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
