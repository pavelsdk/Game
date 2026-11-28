#pragma once

/*
        EditorUI.h - the immediate mode UI of the editor: the GitHub-dark
        leaning theme, the four layered quad lists (solids, images, text,
        icons) flushed into the renderer overlay, and the widget set the
        panels build their layout from. Everything runs on the main thread
        inside one frame: BeginFrame captures the input edges, the panels
        draw, Flush submits.
*/

#include "../Kernel/Font/Font.h"
#include "../Kernel/ThirdParty/Utf8/utf8.h"

#include <string.h>

// Longest text a widget copies for truncation or measurement.
#define EDITOR_UI_MAX_TEXT 512

// UI metrics in pixels.
#define EDITOR_UI_MENU_HEIGHT 26
#define EDITOR_UI_TOOLBAR_HEIGHT 38
#define EDITOR_UI_STATUS_HEIGHT 24
#define EDITOR_UI_PANEL_MIN_WIDTH 200
#define EDITOR_UI_TEXT_PAD 8
#define EDITOR_UI_ROW_HEIGHT 24
#define EDITOR_UI_COMPACT_ROW 20
#define EDITOR_UI_SCROLL_WIDTH 10
#define EDITOR_UI_SPLITTER_WIDTH 5
#define EDITOR_UI_TAB_HEIGHT 28

// One rect in UI pixels (top-left origin).
typedef struct EditorRect
{
        F32 X;
        F32 Y;
        F32 Width;
        F32 Height;
} EditorRect;

// One 0xAABBGGRR color (RENDERER_UI_COLOR packs the same layout), rgb in
// display space: the Ui shader linearizes it for the sRGB attachment.
typedef U32 EditorColor;

// Pack a color written as 0xRRGGBB plus an 0..255 alpha into the overlay
// vertex layout (the R byte is the lowest, see RENDERER_UI_COLOR).
#define EDITOR_COLOR(RGB, Alpha) ((EditorColor)((((U32)(RGB) >> 16) & 0xFFu) | (((U32)(RGB)) & 0xFF00u) | ((((U32)(RGB)) << 16) & 0xFF0000u) | ((U32)(Alpha) << 24)))

/* The theme: GitHub Primer dark nudged towards a calmer blue-slate palette
 * (softer canvas, warmer panel greys, a brighter accent pair). */
typedef struct EditorTheme
{
        EditorColor Window; // the app background
        EditorColor Viewport; // the 3D viewport clear
        EditorColor Panel; // side panel background
        EditorColor PanelRaised; // cards and rows above the panel
        EditorColor PanelOverlay; // dropdowns, menus, tooltips
        EditorColor Border;
        EditorColor BorderStrong;
        EditorColor Text;
        EditorColor TextMuted;
        EditorColor TextFaint;
        EditorColor Accent; // links, focus rings, selection edges
        EditorColor AccentHover;
        EditorColor AccentDim;
        EditorColor Button;
        EditorColor ButtonHover;
        EditorColor ButtonActive;
        EditorColor Primary; // the main action button
        EditorColor PrimaryHover;
        EditorColor Danger;
        EditorColor DangerHover;
        EditorColor Success;
        EditorColor Warning;
        EditorColor Field; // text input background
        EditorColor FieldFocus;
        EditorColor RowHover;
        EditorColor RowSelected;
        EditorColor ScrollBar;
        EditorColor ScrollBarHover;
        EditorColor SwatchBorder;
} EditorTheme;

// Input state of one frame. The down states are reconciled from the OS poll
// in BeginFrame; the press / release / repeat edges and the characters come
// from the window events and live exactly until the next Flush, so a click
// that lands entirely between two frames still registers.

typedef struct EditorUiInput
{
        F32 MouseX;
        F32 MouseY;
        F32 MouseDX; // movement since the previous frame
        F32 MouseDY;
        F32 PrevMouseX;
        F32 PrevMouseY;
        Bool MouseDown[3]; // left, right, middle
        Bool MousePressed[3];
        Bool MouseReleased[3];
        Bool MouseDouble[3];
        F32 Wheel; // positive = up, in lines
        U32 Characters[64]; // UTF-32 codepoints of this frame
        U32 CharacterCount;
        Bool KeyDown[256]; // Win32 virtual keys
        Bool KeyPressed[256];
} EditorUiInput;

// One quad of any layer: a rect, its atlas uv and its color. The clip rect
// comes from the layer entry (regions push their own).
typedef struct EditorQuad
{
        F32 X0;
        F32 Y0;
        F32 X1;
        F32 Y1;
        F32 U0;
        F32 V0;
        F32 U1;
        F32 V1;
        U32 Color;
        RendererTexture* Texture; // NULL in the solid layer (the white default)
        EditorRect Clip;
} EditorQuad;

// Fonts the editor loads at startup (EditorUI_LoadFonts).
typedef struct EditorFonts
{
        Font* Body; // Poppins Regular 13
        Font* BodySmall; // Poppins Regular 11
        Font* Heading; // Poppins SemiBold 13
        Font* Icons; // Remix Icon 15
        Font* IconsLarge; // Remix Icon 18
        Font* IconsHero; // Remix Icon 40 (empty-state art)
} EditorFonts;

typedef struct EditorUi
{
        EditorUiInput Input;
        EditorTheme Theme;
        EditorFonts Fonts;
        F32 Width; // client size of this frame
        F32 Height;
        // hot / active widget identities of this frame (id hashes)
        U32 Hot;
        U32 Active;
        U32 HotNext;
        U32 NextId;
        // id scope stack of this frame: rows push their index so equal labels
        // in different rows stay distinct and ids survive scrolling
        U32 IdStack[16];
        U32 IdDepth;
        // layered quad lists, flushed in order: solids, images, text, icons
        EditorQuad* Solids;
        U32 SolidCount;
        U32 SolidCapacity;
        EditorQuad* Images;
        U32 ImageCount;
        U32 ImageCapacity;
        EditorQuad* Texts;
        U32 TextCount;
        U32 TextCapacity;
        EditorQuad* Icons;
        U32 IconCount;
        U32 IconCapacity;
        // the clip rect widgets currently draw into
        EditorRect Clip;
        EditorRect ClipStack[8]; // BeginScroll / EndScroll pairs
        U32 ClipDepth;
        // the focused text input of this frame (0 = none)
        U32 Focused;
        // small gp the text input pastes the clipboard through
        MemoryGp* ClipboardGp;
        // the tooltip requested this frame (drawn by the flush, on top)
        C8 Tooltip[96];
        F32 TooltipX;
        F32 TooltipY;
        // open dropdown state (one at a time; drawn by the flush on top)
        Bool DropdownOpen;
        EditorRect DropdownBounds;
        U32 DropdownActive;
        const STR* DropdownItems;
        U32 DropdownCount;
        U32 DropdownSelected;
        // mouse capture owner: while set, drags keep going even off the widget
        U32 DragOwner;
        U64 Frame; // blinking cursors and hints key off this
} EditorUi;

// Lifetime

/* Create the fonts (after the renderer and font module are initialized) and
 * zero the UI state. Returns false when a font fails to load. */
Bool EditorUi_Initialize(EditorUi* Ui);

/* Destroy the fonts and the quad lists (after the last Flush). */
void EditorUi_Shutdown(EditorUi* Ui);

// Frame

/* Feed one window event into the input state (call from the window event
 * callback, before or between frames). */
void EditorUi_Event(EditorUi* Ui, const UiEvent* Event);

/* Start a frame: consume the mouse / keyboard state into edges, reset the
 * quad lists and the hot widget. Width / Height name the client area. */
void EditorUi_BeginFrame(EditorUi* Ui, F32 Width, F32 Height);

/* Push the four layers into the renderer overlay of Output, in order. */
void EditorUi_Flush(EditorUi* Ui, RendererOutput* Output);

// Layout helpers

Bool EditorRectContains(EditorRect Rect, F32 X, F32 Y);
EditorRect EditorRectShrink(EditorRect Rect, F32 Inset);
EditorRect EditorRectCutTop(EditorRect* Rect, F32 Height); // slices and advances
EditorRect EditorRectCutBottom(EditorRect* Rect, F32 Height);
EditorRect EditorRectCutLeft(EditorRect* Rect, F32 Width);
EditorRect EditorRectCutRight(EditorRect* Rect, F32 Width);

/* Widget ids: hash of the label, the row seed and the enclosing id scope
 * (see EditorUi_PushId), so equal labels in different rows stay distinct. */
U32 EditorUiId(EditorUi* Ui, STR Label, U32 Seed);

/* Push / pop an id scope: everything drawn between the pair hashes the seed
 * into its ids. List code pushes the row index so ids survive scrolling and
 * equal labels stay distinct. Pairs must balance within a frame. */
void EditorUi_PushId(EditorUi* Ui, U32 Seed);
void EditorUi_PopId(EditorUi* Ui);

// Drawing (all clip against Ui->Clip)

void EditorUi_Rect(EditorUi* Ui, EditorRect Rect, EditorColor Color);
void EditorUi_RectOutline(EditorUi* Ui, EditorRect Rect, EditorColor Color, F32 Thickness);
void EditorUi_HLine(EditorUi* Ui, F32 X, F32 Y, F32 Width, EditorColor Color);
void EditorUi_VLine(EditorUi* Ui, F32 X, F32 Y, F32 Height, EditorColor Color);

/* Top Y of a vertically centered line: the font's real line height, so the
 * em-to-pixel mapping of Font.c lands the text where it looks centered. */
F32 EditorUi_TextY(EditorRect Bounds, const Font* FontData);

void EditorUi_Text(EditorUi* Ui, F32 X, F32 Y, STR Text, Font* FontData, EditorColor Color);
void EditorUi_TextRight(EditorUi* Ui, EditorRect Bounds, STR Text, Font* FontData, EditorColor Color);

/* Truncated to the bounds with a trailing ellipsis; the Tail variant keeps
 * the end of the string, for paths where the last component matters. */
void EditorUi_TextClipped(EditorUi* Ui, EditorRect Bounds, STR Text, Font* FontData, EditorColor Color);
void EditorUi_TextClippedTail(EditorUi* Ui, EditorRect Bounds, STR Text, Font* FontData, EditorColor Color);

/* Pack linear 0..1 channels into a displayable swatch color (the sRGB
 * encoding of the value). */
U32 EditorUi_SwatchColor(const F32 Linear[3]);

void EditorUi_Icon(EditorUi* Ui, F32 X, F32 Y, F32 Size, U32 Codepoint, EditorColor Color);
void EditorUi_Image(EditorUi* Ui, EditorRect Rect, RendererTexture* Texture, EditorColor Tint);
F32 EditorUi_TextWidth(EditorUi* Ui, STR Text, Font* FontData);

// Widgets

/* Push Button: label plus optional icon (0 = none). Returns true on the
 * release click inside. */
Bool EditorUi_Button(EditorUi* Ui, EditorRect Rect, STR Label, U32 Icon);
Bool EditorUi_ButtonEx(EditorUi* Ui, EditorRect Rect, STR Label, U32 Icon, EditorColor Background, EditorColor TextColor);

/* Small square button of one icon. Returns true on the click. */
Bool EditorUi_IconButton(EditorUi* Ui, EditorRect Rect, U32 Icon, STR Tooltip);

/* Toolbar toggle that stays pressed while *Toggled is true. */
Bool EditorUi_ToggleButton(EditorUi* Ui, EditorRect Rect, U32 Icon, STR Tooltip, Bool* Toggled);

/* Text button that stays pressed while *Toggled is true. */
Bool EditorUi_Tab(EditorUi* Ui, EditorRect Rect, STR Label, Bool Selected);

/* Checkbox with a trailing label. Returns true on the toggle click. */
Bool EditorUi_Checkbox(EditorUi* Ui, EditorRect Rect, STR Label, Bool* Value);

/* Horizontal drag slider (Min..Max across Rect) with the value at the right
 * end. The stored value is never clamped, only the drawn bar follows the
 * range. Returns true when the value changed this frame. */
Bool EditorUi_Slider(EditorUi* Ui, EditorRect Rect, STR Label, F32* Value, F32 Min, F32 Max);

/* R/G/B sliders plus a swatch. Returns true when the color changed. */
Bool EditorUi_ColorEdit(EditorUi* Ui, EditorRect Rect, STR Label, F32 Color[3]);

/* Single line text input. Returns true when the text changed (typed or
 * edited); Enter or Esc clears the focus, a click toggles it, Ctrl+C / X / V
 * work on the whole field and long text scrolls under the caret. */
Bool EditorUi_TextInput(EditorUi* Ui, EditorRect Rect, C8* Buffer, U32 Capacity);

/* Selectable list row. Returns true on the click (the selection itself is
 * the caller's state). */
Bool EditorUi_Selectable(EditorUi* Ui, EditorRect Rect, STR Label, U32 Icon, EditorColor Swatch, Bool Selected);

/* Dropdown combo: the current item shows in Rect, the list opens as an
 * overlay. Items is an array of STR. Returns true when a new item was
 * picked (Index updated). */
Bool EditorUi_Combo(EditorUi* Ui, EditorRect Rect, U32* Index, const STR* Items, U32 Count);

/* Section header with a collapse chevron. Returns true when toggled. */
Bool EditorUi_Header(EditorUi* Ui, EditorRect Rect, STR Label, U32 Icon, Bool* Open);

/* Vertical scrollbar next to a scroll region: advances Scroll (clamped into
 * [0, MaxScroll]) and returns the clamped value. ContentHeight names the
 * full pixel height the region shows. */
F32 EditorUi_Scrollbar(EditorUi* Ui, EditorRect Rect, F32 Scroll, F32 ContentHeight);

/* A scroll region: pushes the clip rect (intersected with the enclosing
 * one), eats the wheel over Bounds and returns the scroll offset the content
 * should draw at (positive scrolls the content up). Call EditorUi_EndScroll
 * when the region content ends. */
F32 EditorUi_BeginScroll(EditorUi* Ui, EditorRect Bounds, F32* Scroll, F32 ContentHeight);
void EditorUi_EndScroll(EditorUi* Ui);

/* Request a tooltip at the current mouse position (shown by the flush). */
void EditorUi_SetTooltip(EditorUi* Ui, STR Text);
